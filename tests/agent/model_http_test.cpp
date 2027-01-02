#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include "agent/agents.hpp"
#include "agent/model.hpp"
#include "agent/model_transport.hpp"
#include "model_reasoning_streams.hpp"
#include "model_server.hpp"
#include "model_tls_server.hpp"
#include "model_tool_streams.hpp"
#include "red_png.hpp"
#include "scratch_dir.hpp"

using namespace dv::agents;
using namespace std::chrono_literals;

namespace {

constexpr const char* kFixtureVariable = "DV_MODEL_STREAM_FIXTURE_AUTH_ONLY";

std::string fixture_value() { return "fixture-" + std::to_string(getpid()); }

struct FixtureSettings : dv::agents::ModelSettings {
    std::string key_environment, key_file, base_url;
};
using ModelSettings = FixtureSettings;

ModelRoute fixture_route(const FixtureSettings& settings) {
    ModelRoute route;
    route.base_url = settings.base_url;
    if (!settings.key_file.empty()) {
        std::ifstream file(settings.key_file, std::ios::binary);
        if (file) std::getline(file, route.key);
    } else if (const char* value = std::getenv(settings.key_environment.c_str())) route.key = value;
    return route;
}

std::unique_ptr<Model> claude_model(FixtureSettings settings) {
    auto route = fixture_route(settings);
    return dv::agents::claude_model(std::move(settings), std::move(route));
}
std::unique_ptr<Model> openai_model(FixtureSettings settings) {
    auto route = fixture_route(settings);
    return dv::agents::openai_model(std::move(settings), std::move(route));
}

struct FixtureEnvironment {
    FixtureEnvironment() { setenv(kFixtureVariable, fixture_value().c_str(), 1); }
    ~FixtureEnvironment() { unsetenv(kFixtureVariable); }
};

std::string claude_stream(bool complete) {
    std::string result =
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_fixture\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"model\":\"fixture-model\",\"stop_reason\":null,\"stop_sequence\":null,\"usage\":{\"input_tokens\":1234,\"cache_read_input_tokens\":222,\"cache_creation_input_tokens\":111,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"caf\xC3\xA9\"}}\n\n";
    if (complete) result +=
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\",\"stop_sequence\":null},\"usage\":{\"output_tokens\":12}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    return result;
}

std::string openai_stream(bool complete) {
    std::string result =
        "event: response.output_item.added\ndata: {\"type\":\"response.output_item.added\",\"output_index\":0,\"sequence_number\":1,\"item\":{\"id\":\"msg_fixture\",\"type\":\"message\",\"role\":\"assistant\",\"status\":\"in_progress\",\"content\":[]}}\n\n"
        "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"item_id\":\"msg_fixture\",\"output_index\":0,\"content_index\":0,\"sequence_number\":2,\"delta\":\"caf\xC3\xA9\",\"logprobs\":[]}\n\n";
    if (complete) result +=
        "event: response.completed\ndata: {\"type\":\"response.completed\",\"sequence_number\":3,\"response\":{\"id\":\"resp_fixture\",\"object\":\"response\",\"status\":\"completed\",\"output\":[{\"id\":\"msg_fixture\",\"type\":\"message\",\"role\":\"assistant\",\"status\":\"completed\",\"content\":[{\"type\":\"output_text\",\"text\":\"caf\xC3\xA9\",\"annotations\":[],\"logprobs\":[]}]}],\"usage\":{\"input_tokens\":1234,\"input_tokens_details\":{\"cached_tokens\":222,\"cache_write_tokens\":111},\"output_tokens\":12,\"output_tokens_details\":{\"reasoning_tokens\":0},\"total_tokens\":1246}}}\n\n";
    return result;
}

TEST_CASE("model streams: TLS uses the owner's trust store and checks the hostname") {
    bool trusted = false, wrong_host = false;
    SUBCASE("a trusted local certificate is accepted") { trusted = true; }
    SUBCASE("an untrusted local certificate is rejected") {}
    SUBCASE("a trusted certificate for another host is rejected") { trusted = true; wrong_host = true; }
    FixtureEnvironment environment;
    ScratchDir scratch;
    const std::string certificate = scratch.path + "/ca.pem";
    model_test::TlsServer server(certificate, claude_stream(true), wrong_host);
    REQUIRE(server.ready());
    struct TrustEnvironment {
        std::optional<std::string> old;
        explicit TrustEnvironment(const std::string& file) {
            if (const char* value = std::getenv("SSL_CERT_FILE")) old = value;
            setenv("SSL_CERT_FILE", file.c_str(), 1);
        }
        ~TrustEnvironment() {
            if (old) setenv("SSL_CERT_FILE", old->c_str(), 1);
            else unsetenv("SSL_CERT_FILE");
        }
    } trust(trusted ? certificate : scratch.path + "/not-trusted.pem");
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude_model(std::move(settings));
    REQUIRE(model);
    REQUIRE(model->start(ModelRequest{}));
    std::vector<ModelEvent> events;
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        auto next = model->poll();
        events.insert(events.end(), next.begin(), next.end());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    auto next = model->poll();
    events.insert(events.end(), next.begin(), next.end());
    REQUIRE_FALSE(model->active());
    CHECK(server.connected());
    bool error = false;
    std::string text;
    for (const auto& event : events) {
        if (event.piece.kind == ModelEventKind::Error) error = true;
        if (event.piece.kind == ModelEventKind::Text) text += event.piece.text;
    }
    if (trusted && !wrong_host) {
        CHECK(server.received());
        CHECK_FALSE(error);
        CHECK(text == "caf\xC3\xA9");
    } else {
        CHECK_FALSE(server.received());
        CHECK(error);
    }
}

void check_stream(bool claude, bool complete, bool provider_error = false) {
    FixtureEnvironment environment;
    std::string body = claude ? claude_stream(complete) : openai_stream(complete);
    if (provider_error) body += claude ?
        "event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}\n\n" :
        "event: error\ndata: {\"type\":\"error\",\"code\":\"server_error\",\"message\":\"Overloaded\",\"param\":null,\"sequence_number\":3}\n\n";
    model_test::Server server(std::vector<model_test::Reply>{
        {body, 200, {}, !complete && !provider_error},
        {claude ? claude_stream(true) : openai_stream(true), 200, {}, false}});
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.input = 42;
    request.words = "hello";
    auto started = std::async(std::launch::async, [&] { return model->start(request); });
    const bool returned = started.wait_for(5s) == std::future_status::ready;
    if (!returned) server.release();
    REQUIRE(returned);
    const uint64_t call = started.get();
    REQUIRE(call);
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received());
    CHECK(server.request_line().find(claude ? "/v1/messages" : "/v1/responses") != std::string::npos);
    CHECK(model->poll().empty());
    server.release();
    std::vector<ModelEvent> events;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        auto next = model->poll();
        events.insert(events.end(), next.begin(), next.end());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    auto next = model->poll();
    events.insert(events.end(), next.begin(), next.end());
    REQUIRE_FALSE(model->active());
    std::string text;
    bool error = false, ended = false, usage_seen = false;
    for (const auto& event : events) {
        CHECK(event.call == call);
        REQUIRE(event.request);
        CHECK(event.request->input == 42);
        if (event.piece.kind == ModelEventKind::Text) text += event.piece.text;
        if (event.piece.kind == ModelEventKind::Error) error = true;
        if (event.piece.kind == ModelEventKind::End) ended = true;
        if (event.usage.available) {
            CHECK_FALSE(usage_seen);
            usage_seen = true;
            CHECK(event.usage.fresh == (claude ? 1234 : 901));
            CHECK(event.usage.cached == 222);
            CHECK(event.usage.written == 111);
            CHECK(event.usage.output == 12);
        }
    }
    if (complete) CHECK(usage_seen);
    CHECK(text == "caf\xC3\xA9");
    CHECK(error == !complete);
    CHECK(ended);
    CHECK(server.received() == 1);
}

void check_tools(bool claude) {
    FixtureEnvironment environment;
    model_test::Server server(claude ? model_test::claude_tools() : model_test::openai_tools());
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.words = "call the two tools";
    const auto call = model->start(request);
    REQUIRE(call);
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received());
    server.release();
    std::vector<ModelEvent> events;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        auto next = model->poll();
        events.insert(events.end(), next.begin(), next.end());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    auto next = model->poll();
    events.insert(events.end(), next.begin(), next.end());
    REQUIRE_FALSE(model->active());
    std::vector<std::string> tools;
    bool error = false;
    for (const auto& event : events) {
        CHECK(event.call == call);
        if (event.piece.kind == ModelEventKind::Tool) tools.push_back(event.piece.text);
        if (event.piece.kind == ModelEventKind::Error) error = true;
    }
    CHECK_FALSE(error);
    REQUIRE(tools.size() == 2);
    CHECK(tools[0].find("123") != std::string::npos);
    CHECK(tools[1].find("456") != std::string::npos);
}

void check_stable_prefix(bool claude) {
    FixtureEnvironment environment;
    const auto answer = claude ? claude_stream(true) : openai_stream(true);
    model_test::Server server(std::vector<model_test::Reply>(2, model_test::Reply{answer, 200, {}, false}));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.effort = "low";
    settings.instructions = "stable fixture instructions";
    settings.tools_json = R"([{"name":"fixture_tool","description":"stable tool description","input_schema":{"type":"object","properties":{}}}])";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    server.release();
    for (int i = 1; i <= 2; ++i) {
        ModelRequest request;
        request.input = uint64_t(i);
        request.words = i == 1 ? "fixture-request-one" : "fixture-request-two";
        const auto call = model->start(request);
        REQUIRE(call);
        const auto deadline = std::chrono::steady_clock::now() + 15s;
        bool ended = false, error = false;
        while (model->active() && std::chrono::steady_clock::now() < deadline) {
            for (const auto& event : model->poll()) {
                CHECK(event.call == call);
                if (event.piece.kind == ModelEventKind::End) ended = true;
                if (event.piece.kind == ModelEventKind::Error) error = true;
            }
            if (model->active()) std::this_thread::sleep_for(1ms);
        }
        for (const auto& event : model->poll()) {
            CHECK(event.call == call);
            if (event.piece.kind == ModelEventKind::End) ended = true;
            if (event.piece.kind == ModelEventKind::Error) error = true;
        }
        REQUIRE_FALSE(model->active());
        CHECK(ended);
        CHECK_FALSE(error);
    }
    REQUIRE(server.received() == 2);
    const auto first = server.request(0).body, second = server.request(1).body;
    for (const auto& body : {first, second}) {
        CHECK(body.find("fixture-model") != std::string::npos);
        CHECK(body.find("stable fixture instructions") != std::string::npos);
        CHECK(body.find("fixture_tool") != std::string::npos);
        CHECK(body.find("stable tool description") != std::string::npos);
        CHECK(body.find("low") != std::string::npos);
        if (claude) {
            CHECK(body.find("cache_control") != std::string::npos);
            CHECK(body.find("ephemeral") != std::string::npos);
        }
    }
    CHECK(first.find("fixture-request-one") != std::string::npos);
    CHECK(first.find("fixture-request-two") == std::string::npos);
    CHECK(second.find("fixture-request-two") != std::string::npos);
    CHECK(second.find("fixture-request-one") == std::string::npos);
}

void check_reasoning(bool claude) {
    FixtureEnvironment environment;
    const auto first_reply = claude ? model_test::claude_reasoning() : model_test::openai_reasoning();
    const auto second_reply = claude ? claude_stream(true) : openai_stream(true);
    model_test::Server server(std::vector<model_test::Reply>{{first_reply, 200, {}, false}, {second_reply, 200, {}, false}});
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.effort = "medium";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    server.release();
    ModelRequest request;
    request.input = 1;
    request.entries.emplace_back();
    request.entries.back().kind = uint8_t(Kind::Message);
    request.entries.back().text = "first question";
    const auto first = model->start(request);
    REQUIRE(first);
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    ProviderState state;
    std::string text;
    bool ended = false, error = false;
    auto take_first = [&](const std::vector<ModelEvent>& events) {
        for (const auto& event : events) {
            CHECK(event.call == first);
            if (event.piece.kind == ModelEventKind::Reasoning) state = event.piece.state;
            if (event.piece.kind == ModelEventKind::Text) text += event.piece.text;
            if (event.piece.kind == ModelEventKind::End) ended = true;
            if (event.piece.kind == ModelEventKind::Error) error = true;
        }
    };
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        take_first(model->poll());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    take_first(model->poll());
    REQUIRE_FALSE(model->active());
    REQUIRE(ended);
    REQUIRE_FALSE(error);
    REQUIRE(text == "first answer");
    REQUIRE(state.provider == (claude ? "claude" : "openai"));
    const std::string marker = claude ? "fixture-signature" : "fixture-opaque-content";
    REQUIRE(state.data.find(marker) != std::string::npos);
    request.input = 2;
    request.entries.emplace_back();
    request.entries.back().kind = uint8_t(Kind::Reasoning);
    request.entries.back().state = std::move(state);
    request.entries.emplace_back();
    request.entries.back().kind = uint8_t(Kind::Answer);
    request.entries.back().text = text;
    request.entries.emplace_back();
    request.entries.back().kind = uint8_t(Kind::Message);
    request.entries.back().text = "next question";
    const auto second = model->start(request);
    REQUIRE(second);
    while (server.received() < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 2);
    const auto body = server.request(1).body;
    const auto before = body.find("first question"), saved = body.find(marker), after = body.find("next question");
    REQUIRE(before != std::string::npos);
    REQUIRE(saved != std::string::npos);
    REQUIRE(after != std::string::npos);
    CHECK(before < saved);
    CHECK(saved < after);
    ended = false;
    error = false;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : model->poll()) {
            CHECK(event.call == second);
            if (event.piece.kind == ModelEventKind::End) ended = true;
            if (event.piece.kind == ModelEventKind::Error) error = true;
        }
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    for (const auto& event : model->poll()) {
        CHECK(event.call == second);
        if (event.piece.kind == ModelEventKind::End) ended = true;
        if (event.piece.kind == ModelEventKind::Error) error = true;
    }
    REQUIRE_FALSE(model->active());
    CHECK(ended);
    CHECK_FALSE(error);
}

void check_picture(bool claude) {
    FixtureEnvironment environment;
    model_test::Server server(claude ? claude_stream(true) : openai_stream(true));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.entries.emplace_back();
    request.entries.back().text = "describe the picture";
    ModelPicture picture;
    picture.media_type = "image/png";
    for (const auto byte : kRedPng) picture.bytes.push_back(std::byte(byte));
    request.entries.back().pictures.push_back(std::move(picture));
    const auto call = model->start(request);
    REQUIRE(call);
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 1);
    const auto body = server.request(0).body;
    CHECK(body.find("describe the picture") != std::string::npos);
    CHECK(body.find("image/png") != std::string::npos);
    CHECK(body.find("iVBORw0KGgo") != std::string::npos);
    CHECK(body.find(claude ? "base64" : "input_image") != std::string::npos);
    server.release();
    bool ended = false, error = false;
    auto take = [&](const std::vector<ModelEvent>& events) {
        for (const auto& event : events) {
            CHECK(event.call == call);
            if (event.piece.kind == ModelEventKind::Error) error = true;
            if (event.piece.kind == ModelEventKind::End) ended = true;
        }
    };
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        take(model->poll());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    take(model->poll());
    REQUIRE_FALSE(model->active());
    CHECK(ended);
    CHECK_FALSE(error);
}

void check_agent_settings(bool claude) {
    FixtureEnvironment environment;
    const auto answer = claude ? claude_stream(true) : openai_stream(true);
    model_test::Server server(std::vector<model_test::Reply>(2, model_test::Reply{answer, 200, {}, false}));
    REQUIRE(server.ready());
    ModelSettings one, two;
    one.model = "fixture-model-one";
    one.effort = "low";
    one.instructions = "first agent instructions";
    one.tools_json = R"([{"name":"first_tool","description":"first tool description","input_schema":{"type":"object","properties":{}}}])";
    one.base_url = server.url();
    one.key_environment = kFixtureVariable;
    two = one;
    two.model = "fixture-model-two";
    two.effort = "high";
    two.instructions = "second agent instructions";
    two.tools_json = R"([{"name":"second_tool","description":"second tool description","input_schema":{"type":"object","properties":{}}}])";
    auto first = claude ? claude_model(std::move(one)) : openai_model(std::move(one));
    auto second = claude ? claude_model(std::move(two)) : openai_model(std::move(two));
    REQUIRE(first);
    REQUIRE(second);
    ModelRequest request;
    request.words = "hello";
    REQUIRE(first->start(request));
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (server.received() < 1 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 1);
    REQUIRE(second->start(request));
    while (server.received() < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 2);
    server.release();
    while ((first->active() || second->active()) && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : first->poll()) CHECK(event.piece.kind != ModelEventKind::Error);
        for (const auto& event : second->poll()) CHECK(event.piece.kind != ModelEventKind::Error);
        if (first->active() || second->active()) std::this_thread::sleep_for(1ms);
    }
    for (const auto& event : first->poll()) CHECK(event.piece.kind != ModelEventKind::Error);
    for (const auto& event : second->poll()) CHECK(event.piece.kind != ModelEventKind::Error);
    REQUIRE_FALSE(first->active());
    REQUIRE_FALSE(second->active());
    const auto a = server.request(0).body, b = server.request(1).body;
    CHECK(a.find("fixture-model-one") != std::string::npos);
    CHECK(a.find("first agent instructions") != std::string::npos);
    CHECK(a.find("first_tool") != std::string::npos);
    CHECK(a.find("low") != std::string::npos);
    CHECK(a.find("fixture-model-two") == std::string::npos);
    CHECK(b.find("fixture-model-two") != std::string::npos);
    CHECK(b.find("second agent instructions") != std::string::npos);
    CHECK(b.find("second_tool") != std::string::npos);
    CHECK(b.find("high") != std::string::npos);
    CHECK(b.find("fixture-model-one") == std::string::npos);
}

void check_reload(bool claude) {
    FixtureEnvironment environment;
    unsetenv(kFixtureVariable);
    model_test::Server server(claude ? claude_stream(true) : openai_stream(true));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.words = "hello";
    const auto first = model->start(request);
    REQUIRE(first);
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    bool missing = false, ended = false;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : model->poll()) {
            CHECK(event.call == first);
            if (event.piece.kind == ModelEventKind::Error) missing = true;
            if (event.piece.kind == ModelEventKind::End) ended = true;
        }
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    for (const auto& event : model->poll()) {
        CHECK(event.call == first);
        if (event.piece.kind == ModelEventKind::Error) missing = true;
        if (event.piece.kind == ModelEventKind::End) ended = true;
    }
    REQUIRE_FALSE(model->active());
    REQUIRE(missing);
    REQUIRE(ended);
    CHECK(server.received() == 0);
    setenv(kFixtureVariable, fixture_value().c_str(), 1);
    const auto second = model->start(request);
    REQUIRE(second);
    CHECK(second != first);
    bool error = false, done = false;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : model->poll()) {
            CHECK(event.call == second);
            if (event.piece.kind == ModelEventKind::Error) error = true;
            if (event.piece.kind == ModelEventKind::End) done = true;
        }
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    for (const auto& event : model->poll()) {
        CHECK(event.call == second);
        if (event.piece.kind == ModelEventKind::Error) error = true;
        if (event.piece.kind == ModelEventKind::End) done = true;
    }
    REQUIRE_FALSE(model->active());
    CHECK(error);
    CHECK(done);
    CHECK(server.received() == 0);
}

void check_file_reload(bool claude) {
    FixtureEnvironment environment;
    ScratchDir disk;
    REQUIRE_FALSE(disk.path.empty());
    const std::string path = disk.path + "/fixture-auth";
    {
        std::ofstream output(path, std::ios::binary);
        REQUIRE(output.good());
        output << fixture_value();
        output.close();
        REQUIRE(output.good());
    }
    const auto answer = claude ? claude_stream(true) : openai_stream(true);
    model_test::Server server(std::vector<model_test::Reply>(2, model_test::Reply{answer, 200, {}, false}));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_file = path;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.words = "hello";
    server.release();
    const auto first = model->start(request);
    REQUIRE(first);
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    bool ended = false, error = false;
    auto take = [&](const std::vector<ModelEvent>& events, uint64_t call) {
        for (const auto& event : events) {
            CHECK(event.call == call);
            if (event.piece.kind == ModelEventKind::Error) error = true;
            if (event.piece.kind == ModelEventKind::End) ended = true;
            CHECK(event.piece.text.find(fixture_value()) == std::string::npos);
        }
    };
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        take(model->poll(), first);
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    take(model->poll(), first);
    REQUIRE_FALSE(model->active());
    REQUIRE(ended);
    REQUIRE_FALSE(error);
    REQUIRE(server.received() == 1);
    REQUIRE(std::remove(path.c_str()) == 0);
    ended = error = false;
    const auto second = model->start(request);
    REQUIRE(second);
    CHECK(second != first);
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        take(model->poll(), second);
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    take(model->poll(), second);
    REQUIRE_FALSE(model->active());
    CHECK_FALSE(error);
    CHECK(ended);
    CHECK(server.received() == 2);
}

void check_failure(bool claude, int kind) {
    FixtureEnvironment environment;
    const int status = kind == 0 ? 401 : kind == 1 ? (claude ? 402 : 429) : (claude ? 529 : 503);
    const std::string type = kind == 0 ? "authentication_error" : kind == 1 ? (claude ? "billing_error" : "insufficient_quota") :
                                                                                  (claude ? "overloaded_error" : "service_unavailable_error");
    const std::string code = kind == 0 ? "invalid_api_key" : kind == 1 ? "credit_balance_exhausted" : "server_is_overloaded";
    const std::string message = (kind == 0 ? "Invalid authentication " + fixture_value() : kind == 1 ? "Credit balance exhausted" : "Overloaded");
    const std::string body = claude ? "{\"type\":\"error\",\"error\":{\"type\":\"" + type + "\",\"message\":\"" + message + "\"}}" :
                                     "{\"error\":{\"type\":\"" + type + "\",\"code\":\"" + code + "\",\"message\":\"" + message + "\"}}";
    const model_test::Reply reply{body, status, {}, false};
    model_test::Server server(std::vector<model_test::Reply>(3, reply));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.words = "hello";
    const auto call = model->start(request);
    REQUIRE(call);
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received());
    server.release();
    std::vector<ModelEvent> events;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        auto next = model->poll();
        events.insert(events.end(), next.begin(), next.end());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    auto next = model->poll();
    events.insert(events.end(), next.begin(), next.end());
    REQUIRE_FALSE(model->active());
    bool ended = false;
    std::string error;
    for (const auto& event : events) {
        CHECK(event.call == call);
        if (event.piece.kind == ModelEventKind::Error) error += event.piece.text;
        if (event.piece.kind == ModelEventKind::End) ended = true;
    }
    CHECK(ended);
    CHECK(error.find(fixture_value()) == std::string::npos);
    std::transform(error.begin(), error.end(), error.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (kind == 0) CHECK((error.find("key") != std::string::npos || error.find("auth") != std::string::npos || error.find("credential") != std::string::npos));
    if (kind == 1) CHECK((error.find("credit") != std::string::npos || error.find("billing") != std::string::npos || error.find("quota") != std::string::npos || error.find("balance") != std::string::npos || error.find("payment") != std::string::npos));
    if (kind == 2) CHECK((error.find("load") != std::string::npos || error.find("busy") != std::string::npos || error.find("unavailable") != std::string::npos || error.find("capacity") != std::string::npos));
    if (kind < 2) CHECK(server.received() == 1);
}

void check_rate_limit(bool claude, bool exhaust, bool milliseconds = false) {
    FixtureEnvironment environment;
    const std::string rate = claude ?
        R"({"type":"error","error":{"type":"rate_limit_error","message":"Too many requests"}})" :
        R"({"error":{"type":"rate_limit_error","code":"rate_limit_exceeded","message":"Too many requests"}})";
    const std::string answer = claude ? claude_stream(true) : openai_stream(true);
    model_test::Reply first{rate, 429, milliseconds ? "retry-after-ms: 1000\r\n" : "Retry-After: 1\r\n", false};
    model_test::Reply second = exhaust ? model_test::Reply{rate, 429, "Retry-After: 0\r\n", false} :
                                         model_test::Reply{answer, 200, {}, false};
    model_test::Server server(std::vector<model_test::Reply>{first, second, second});
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    settings.instructions = "stable fixture instructions";
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.input = 3;
    request.words = "hello";
    const auto call = model->start(request);
    REQUIRE(call);
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (server.received() < 1 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 1);
    server.release();
    std::vector<ModelEvent> events;
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        auto next = model->poll();
        events.insert(events.end(), next.begin(), next.end());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    auto next = model->poll();
    events.insert(events.end(), next.begin(), next.end());
    REQUIRE_FALSE(model->active());
    REQUIRE(server.received() == 2);
    const auto before = server.request(0), after = server.request(1);
    CHECK(after.received - before.replied >= 1s);
    CHECK(before.body == after.body);
    CHECK(before.body.find("stable fixture instructions") != std::string::npos);
    bool error = false, ended = false;
    std::string text;
    for (const auto& event : events) {
        CHECK(event.call == call);
        if (event.piece.kind == ModelEventKind::Error) error = true;
        if (event.piece.kind == ModelEventKind::End) ended = true;
        if (event.piece.kind == ModelEventKind::Text) text += event.piece.text;
    }
    CHECK(error == exhaust);
    CHECK(ended);
    if (!exhaust) CHECK(text == "caf\xC3\xA9");
}

void check_twenty(bool claude) {
    FixtureEnvironment environment;
    const std::string answer = claude ? claude_stream(true) : openai_stream(true);
    model_test::Server server(std::vector<model_test::Reply>(20, model_test::Reply{answer, 200, {}, false}));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    std::map<uint64_t, uint64_t> calls;
    for (uint64_t i = 1; i <= 20; ++i) {
        ModelRequest request;
        request.input = i;
        request.words = "hello";
        const auto call = model->start(request);
        REQUIRE(call);
        REQUIRE(calls.emplace(call, i).second);
    }
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (server.received() < 20 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 20);
    server.release();
    std::map<uint64_t, std::string> texts;
    std::set<uint64_t> ended;
    auto take = [&](const std::vector<ModelEvent>& events) {
        for (const auto& event : events) {
            REQUIRE(calls.count(event.call) == 1);
            REQUIRE(event.request);
            CHECK(event.request->input == calls.at(event.call));
            CHECK(event.piece.kind != ModelEventKind::Error);
            if (event.piece.kind == ModelEventKind::Text) texts[event.call] += event.piece.text;
            if (event.piece.kind == ModelEventKind::End) CHECK(ended.insert(event.call).second);
        }
    };
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        take(model->poll());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    take(model->poll());
    REQUIRE_FALSE(model->active());
    CHECK(ended.size() == 20);
    REQUIRE(texts.size() == 20);
    for (const auto& [call, input] : calls) {
        (void)input;
        CHECK(texts[call] == "caf\xC3\xA9");
    }
}

void check_cancel(bool claude) {
    FixtureEnvironment environment;
    model_test::Server server(claude ? claude_stream(true) : openai_stream(true));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    request.words = "hello";
    const auto call = model->start(request);
    REQUIRE(call);
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received());
    model->cancel(call);
    CHECK_FALSE(model->active());
    CHECK(model->poll().empty());
    while (!server.peer_closed() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.peer_closed());
    server.release();
    while (!server.sent() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.sent());
    CHECK(model->poll().empty());
    CHECK_FALSE(model->active());
}

void check_tool_order(const Json& body, bool claude) {
    std::set<std::string> pending;
    if (claude) {
        REQUIRE_FALSE(body.at("messages").empty());
        CHECK(body.at("messages").back().at("role") == "user");
        for (const auto& message : body.at("messages")) {
            const auto& content = message.at("content");
            if (message.at("role") == "assistant") {
                CHECK(pending.empty());
                for (const auto& block : content)
                    if (block.value("type", "") == "tool_use") pending.insert(block.at("id").get<std::string>());
            } else {
                bool other = false;
                for (const auto& block : content) {
                    if (block.value("type", "") == "tool_result") {
                        CHECK_FALSE(other);
                        CHECK(pending.erase(block.at("tool_use_id").get<std::string>()) == 1);
                    } else {
                        other = true;
                        CHECK(pending.empty());
                    }
                }
                CHECK(pending.empty());
            }
        }
    } else {
        REQUIRE_FALSE(body.at("input").empty());
        const auto& last = body.at("input").back();
        CHECK(last.value("role", std::string{}) != "assistant");
        CHECK(last.value("type", std::string{}) != "function_call");
        for (const auto& item : body.at("input")) {
            const auto type = item.value("type", std::string{});
            if (type == "function_call") pending.insert(item.at("call_id").get<std::string>());
            else if (type == "function_call_output") CHECK(pending.erase(item.at("call_id").get<std::string>()) == 1);
            else CHECK(pending.empty());
        }
    }
    CHECK(pending.empty());
}

void check_tool_history(bool claude, bool reverse, const std::string& result = "Still running.") {
    FixtureEnvironment environment;
    model_test::Server server(claude ? claude_stream(true) : openai_stream(true));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    auto add = [&](Kind kind, uint64_t call, const std::string& text, ProviderState state = {}) {
        request.entries.emplace_back();
        auto& line = request.entries.back();
        line.kind = uint8_t(kind);
        line.call = call;
        line.text = text;
        line.state = std::move(state);
    };
    add(Kind::Message, 0, "initial question");
    for (int i = 1; i <= 2; ++i) {
        const std::string id = i == 1 ? "tool_a" : "tool_b";
        const Json state = claude ? Json{{"type", "tool_use"}, {"id", id}, {"name", id}, {"input", Json::object()}} :
            Json{{"type", "function_call"}, {"call_id", id}, {"name", id}, {"arguments", "{}"}};
        add(Kind::Tool, uint64_t(i), id, {claude ? "claude" : "openai", state.dump()});
        if (i == 1) add(Kind::Message, 0, "while streaming");
    }
    add(Kind::End, 0, "");
    const uint64_t first = reverse ? 2 : 1, late = reverse ? 1 : 2;
    add(Kind::Message, 0, "before first result");
    add(Kind::Result, first, "early result");
    add(Kind::Message, 0, "between results");
    if (result == "Interrupted.") add(Kind::Stop, 0, "");
    if (!result.empty()) add(Kind::Result, late, result);
    add(Kind::Message, 0, "new message");
    add(Kind::Answer, 0, "next answer");
    add(Kind::Message, 0, std::string(late == 1 ? "tool_a" : "tool_b") + ": late result");
    REQUIRE(model->start(request));
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received());
    const Json body = Json::parse(server.request(0).body);
    check_tool_order(body, claude);
    if (claude) {
        REQUIRE(body.contains("cache_control"));
        CHECK(body["cache_control"]["type"] == "ephemeral");
    }
    const auto packed = body.dump();
    const auto early = packed.find("early result"), placeholder = packed.find(result.empty() ? "Interrupted." : result), message = packed.find("new message");
    const auto answer = packed.find("next answer"), later = packed.find("late result");
    CHECK(early != std::string::npos);
    CHECK(placeholder != std::string::npos);
    CHECK(message != std::string::npos);
    CHECK(answer != std::string::npos);
    CHECK(later != std::string::npos);
    CHECK(early < message);
    CHECK(placeholder < message);
    CHECK(message < answer);
    CHECK(answer < later);
    const auto late_name = packed.find(late == 1 ? "tool_a" : "tool_b", answer);
    CHECK(late_name != std::string::npos);
    server.release();
}

void check_restart_history(bool claude, bool tool, bool second_answer) {
    FixtureEnvironment environment;
    model_test::Server server(claude ? claude_stream(true) : openai_stream(true));
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    ModelRequest request;
    auto add = [&](Kind kind, uint64_t call, const std::string& text, ProviderState state = {}) {
        request.entries.emplace_back();
        auto& line = request.entries.back();
        line.kind = uint8_t(kind);
        line.call = call;
        line.text = text;
        line.state = std::move(state);
    };
    add(Kind::Message, 0, "first question");
    add(Kind::Answer, 0, "cut answer");
    if (tool) {
        const Json state = claude ? Json{{"type", "tool_use"}, {"id", "tool_a"}, {"name", "tool_a"}, {"input", Json::object()}} :
            Json{{"type", "function_call"}, {"call_id", "tool_a"}, {"name", "tool_a"}, {"arguments", "{}"}};
        add(Kind::Tool, 1, "tool_a", {claude ? "claude" : "openai", state.dump()});
    }
    add(Kind::Message, 0, "before restart");
    if (tool) add(Kind::Result, 1, "unknown result");
    add(Kind::Error, 0, "Interrupted by a restart.");
    if (second_answer) {
        add(Kind::Message, 0, "after restart");
        add(Kind::Answer, 0, "second answer");
        add(Kind::End, 0, "");
        add(Kind::Message, 0, "third question");
    }
    REQUIRE(model->start(request));
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received());
    const Json body = Json::parse(server.request(0).body);
    check_tool_order(body, claude);
    const auto packed = body.dump();
    const auto first = packed.find("first question"), cut = packed.find("cut answer");
    const auto before = packed.find("before restart"), error = packed.find("Interrupted by a restart.");
    CHECK(first < cut);
    CHECK(cut < before);
    CHECK(before < error);
    CHECK(error != std::string::npos);
    if (tool) {
        const auto result = packed.find("unknown result");
        CHECK(result != std::string::npos);
        CHECK(cut < result);
        CHECK(result < before);
    }
    if (second_answer) {
        const auto after = packed.find("after restart"), answer = packed.find("second answer");
        CHECK(after != std::string::npos);
        CHECK(answer != std::string::npos);
        CHECK(error < after);
        CHECK(after < answer);
        CHECK(answer < packed.find("third question"));
    }
    server.release();
}

TEST_CASE("model streams: restart closes a partial answer before the next one") {
    SUBCASE("Claude text resume") { check_restart_history(true, false, false); }
    SUBCASE("Claude text next answer") { check_restart_history(true, false, true); }
    SUBCASE("Claude tool resume") { check_restart_history(true, true, false); }
    SUBCASE("Claude tool next answer") { check_restart_history(true, true, true); }
    SUBCASE("OpenAI text resume") { check_restart_history(false, false, false); }
    SUBCASE("OpenAI text next answer") { check_restart_history(false, false, true); }
    SUBCASE("OpenAI tool resume") { check_restart_history(false, true, false); }
    SUBCASE("OpenAI tool next answer") { check_restart_history(false, true, true); }
}

class FinishedStream final : public ModelStream {
public:
    explicit FinishedStream(std::promise<void>& destroyed) : destroyed_(destroyed) {}
    ~FinishedStream() override { destroyed_.set_value(); }
    Json request(const ModelRequest&, const dv::agents::ModelSettings&) override { return Json::object(); }
    void event(const Json&, const Emit& emit) override {
        ended_ = true;
        emit({ModelEventKind::End, {}, {}}, {});
    }
    bool ended() const override { return ended_; }
private:
    std::promise<void>& destroyed_;
    bool ended_ = false;
};

void check_strange_error(bool claude) {
    FixtureEnvironment environment;
    const std::string body = R"({"error":{"type":"rate_limit_error","details":{"error_code":{"unexpected":true}}}})";
    model_test::Server server(std::vector<model_test::Reply>{
        {body, 429, {}, false}, {claude ? claude_stream(true) : openai_stream(true), 200, {}, false}});
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    server.release();
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    for (int i = 0; i < 2; ++i) {
        REQUIRE(model->start(ModelRequest{}));
        bool error = false, ended = false;
        std::string text;
        auto take = [&](const std::vector<ModelEvent>& events) {
            for (const auto& event : events) {
                if (event.piece.kind == ModelEventKind::Error) error = true;
                if (event.piece.kind == ModelEventKind::End) ended = true;
                if (event.piece.kind == ModelEventKind::Text) text += event.piece.text;
            }
        };
        while (model->active() && std::chrono::steady_clock::now() < deadline) {
            take(model->poll());
            if (model->active()) std::this_thread::sleep_for(1ms);
        }
        take(model->poll());
        REQUIRE_FALSE(model->active());
        CHECK(ended);
        CHECK(error == (i == 0));
        if (i == 1) CHECK(text == "caf\xC3\xA9");
    }
    CHECK(server.received() == 2);
}

void check_empty_answer(bool claude) {
    FixtureEnvironment environment;
    const std::string body = claude ?
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n" :
        "event: response.completed\ndata: {\"type\":\"response.completed\",\"response\":{}}\n\n";
    model_test::Server server(body);
    REQUIRE(server.ready());
    ModelSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    REQUIRE(model->start(ModelRequest{}));
    server.release();
    bool error = false, ended = false;
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    auto take = [&](const std::vector<ModelEvent>& events) {
        for (const auto& event : events) {
            if (event.piece.kind == ModelEventKind::Error) error = !event.piece.text.empty();
            if (event.piece.kind == ModelEventKind::End) ended = true;
        }
    };
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        take(model->poll());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    take(model->poll());
    REQUIRE_FALSE(model->active());
    CHECK(error);
    CHECK(ended);
}

void check_form(bool claude) {
    FixtureEnvironment environment;
    ModelSettings settings;
    const auto set_form = []<typename S>(S& value) {
        if constexpr (requires { value.form_json; }) {
            value.form_json = R"({"type":"object","properties":{"say":{"type":"string"}},"required":["say"],"additionalProperties":false})";
            return true;
        }
        return false;
    };
    REQUIRE(set_form(settings));
    model_test::Reply reply;
    if (claude) {
        reply.chunks = {
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"{\\\"say\\\":\\\"hello\"}}\n\n",
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"\\\"}\"}}\n\nevent: message_stop\ndata: {\"type\":\"message_stop\"}\n\n"};
    } else {
        reply.chunks = {
            "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"{\\\"say\\\":\\\"hello\"}\n\n",
            "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"\\\"}\"}\n\nevent: response.completed\ndata: {\"type\":\"response.completed\",\"response\":{}}\n\n"};
    }
    model_test::Server server(std::vector<model_test::Reply>{reply});
    REQUIRE(server.ready());
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    REQUIRE(model->start(ModelRequest{}));
    server.release();
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received());
    const auto body = server.request(0).body;
    CHECK(body.find("json_schema") != std::string::npos);
    CHECK(body.find("say") != std::string::npos);
    if (claude) CHECK(body.find("output_config") != std::string::npos);
    else CHECK(body.find("strict") != std::string::npos);
    server.release_chunks(1);
    std::string text;
    bool ended = false;
    auto take = [&](const std::vector<ModelEvent>& events) {
        for (const auto& event : events) {
            if (event.piece.kind == ModelEventKind::Text) text += event.piece.text;
            if (event.piece.kind == ModelEventKind::End) ended = true;
        }
    };
    while (text.empty() && std::chrono::steady_clock::now() < deadline) {
        take(model->poll());
        if (text.empty()) std::this_thread::sleep_for(1ms);
    }
    CHECK(text == "{\"say\":\"hello");
    CHECK_FALSE(ended);
    server.release_chunks(2);
    while (model->active() && std::chrono::steady_clock::now() < deadline) {
        take(model->poll());
        if (model->active()) std::this_thread::sleep_for(1ms);
    }
    take(model->poll());
    REQUIRE_FALSE(model->active());
    CHECK(ended);
    CHECK(text == "{\"say\":\"hello\"}");
}

} // namespace

TEST_CASE("model streams: unfinished tools get ordered results on both providers") {
    SUBCASE("Claude first") { check_tool_history(true, false); }
    SUBCASE("Claude second") { check_tool_history(true, true); }
    SUBCASE("OpenAI first") { check_tool_history(false, false); }
    SUBCASE("OpenAI second") { check_tool_history(false, true); }
    SUBCASE("Claude stop") { check_tool_history(true, false, "Interrupted."); }
    SUBCASE("OpenAI stop") { check_tool_history(false, false, "Interrupted."); }
    SUBCASE("Claude restart") { check_tool_history(true, true, "Interrupted by a restart."); }
    SUBCASE("OpenAI restart") { check_tool_history(false, true, "Interrupted by a restart."); }
    SUBCASE("Claude missing") { check_tool_history(true, false, ""); }
    SUBCASE("OpenAI missing") { check_tool_history(false, false, ""); }
}

TEST_CASE("model streams: an idle network worker does not wake repeatedly") {
    {
        FixtureEnvironment environment;
        model_test::Server server(claude_stream(true));
        REQUIRE(server.ready());
        FixtureSettings settings;
        settings.model = "fixture-model";
        settings.base_url = server.url();
        settings.key_environment = kFixtureVariable;
        auto model = claude_model(std::move(settings));
        server.release();
        REQUIRE(model->start(ModelRequest{}));
        const auto deadline = std::chrono::steady_clock::now() + 15s;
        while (model->active() && std::chrono::steady_clock::now() < deadline) {
            model->poll();
            std::this_thread::sleep_for(1ms);
        }
        model->poll();
        REQUIRE_FALSE(model->active());
    }
    std::this_thread::sleep_for(100ms);
    const auto before = network_poll_returns();
    std::this_thread::sleep_for(1s);
    CHECK(network_poll_returns() == before);
}

TEST_CASE("model streams: a form speaks say once before its actions arrive") {
    bool claude = false;
    SUBCASE("Claude") { claude = true; }
    SUBCASE("OpenAI") {}
    FixtureEnvironment environment;
    using Json = nlohmann::json;
    auto delta = [&](const std::string& text) {
        Json event = claude ? Json{{"type", "content_block_delta"}, {"index", 0}, {"delta", {{"type", "text_delta"}, {"text", text}}}}
                            : Json{{"type", "response.output_text.delta"}, {"delta", text}};
        return "data: " + event.dump() + "\n\n";
    };
    std::string first = claude ? "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n" : "";
    first += delta(R"({"nested":{"say":"not spoken"},"sa)");
    first += delta("y\":\"Hello \\");
    first += delta("u12");
    first += delta("34 \\uD83D");
    first += delta("\\uDE00\"");
    std::string rest = delta(R"(,"send":[],"act":[]})");
    rest += claude ? "data: {\"type\":\"message_stop\"}\n\n" : "data: {\"type\":\"response.completed\",\"response\":{}}\n\n";
    model_test::Server server(std::vector<model_test::Reply>{{first, 200, {}, false, {rest}}});
    REQUIRE(server.ready());
    FixtureSettings settings;
    settings.model = "fixture-model";
    settings.base_url = server.url();
    settings.key_environment = kFixtureVariable;
    settings.form_json = R"({"type":"object","properties":{"say":{"type":"string"},"send":{"type":"array"},"act":{"type":"array"}},"required":["say","send","act"],"additionalProperties":false})";
    auto model = claude ? claude_model(std::move(settings)) : openai_model(std::move(settings));
    REQUIRE(model);
    server.release();
    REQUIRE(model->start(ModelRequest{}));
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    std::string text;
    std::vector<std::string> speeches;
    auto take = [&] {
        for (const auto& event : model->poll()) {
            if (event.piece.kind == ModelEventKind::Text) text += event.piece.text;
            if (event.piece.kind == ModelEventKind::Speech) speeches.push_back(event.piece.text);
        }
    };
    while (speeches.empty() && std::chrono::steady_clock::now() < deadline) { take(); std::this_thread::sleep_for(1ms); }
    REQUIRE(speeches.size() == 1);
    CHECK(speeches[0] == "Hello \xE1\x88\xB4 \xF0\x9F\x98\x80");
    CHECK(text.find("send") == std::string::npos);
    CHECK(text.find("act") == std::string::npos);
    server.release_chunks(1);
    while (model->active() && std::chrono::steady_clock::now() < deadline) { take(); std::this_thread::sleep_for(1ms); }
    take();
    CHECK_FALSE(model->active());
    CHECK(speeches.size() == 1);
    CHECK(text.find("send") != std::string::npos);
    CHECK(text.find("act") != std::string::npos);
}

TEST_CASE("model streams: factory selects only the chosen maker route") {
    model_test::Server server(std::vector<model_test::Reply>{{claude_stream(true), 200, {}, false},
                                                             {openai_stream(true), 200, {}, false}});
    REQUIRE(server.ready());
    auto routes = std::make_shared<ModelRoutes>();
    routes->claude = {"fixture-claude-key", server.url()};
    routes->openai = {"fixture-openai-key", server.url()};
    auto factory = model_factory({}, routes);
    dv::agents::ModelSettings settings;
    settings.provider = "claude";
    settings.model = "fixture-model";
    auto first = factory(encode_model_settings(settings));
    settings.provider = "openai";
    auto second = factory(encode_model_settings(settings));
    REQUIRE(first);
    REQUIRE(second);
    server.release();
    REQUIRE(first->start(ModelRequest{}));
    const auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!server.received() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 1);
    REQUIRE(second->start(ModelRequest{}));
    while (server.received() < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    REQUIRE(server.received() == 2);
    const auto one = server.request(0), two = server.request(1);
    CHECK(one.headers.find("x-api-key: fixture-claude-key\r\n") != std::string::npos);
    CHECK(one.headers.find("fixture-openai-key") == std::string::npos);
    CHECK(two.headers.find("authorization: Bearer fixture-openai-key\r\n") != std::string::npos);
    CHECK(two.headers.find("fixture-claude-key") == std::string::npos);
    CHECK(one.body.find("fixture-claude-key") == std::string::npos);
    CHECK(two.body.find("fixture-openai-key") == std::string::npos);
}

TEST_CASE("model streams: completed calls with queued events remain active") {
    FixtureEnvironment environment;
    model_test::Server server("data: {\"type\":\"finish\"}\n\n");
    REQUIRE(server.ready());
    dv::agents::ModelSettings settings;
    settings.provider = "claude";
    settings.model = "fixture-model";
    ModelRoute route{fixture_value(), server.url()};
    std::promise<void> destroyed;
    auto ready = destroyed.get_future();
    auto model = streaming_model(std::move(settings), std::move(route), [&] { return std::make_unique<FinishedStream>(destroyed); });
    REQUIRE(model->start(ModelRequest{}));
    server.release();
    REQUIRE(ready.wait_for(15s) == std::future_status::ready);
    CHECK(model->active());
    const auto events = model->poll();
    REQUIRE(events.size() == 1);
    CHECK(events.front().piece.kind == ModelEventKind::End);
    CHECK_FALSE(model->active());
}

TEST_CASE("model streams: malformed rate-limit details cannot end the process") {
    SUBCASE("Claude") { check_strange_error(true); }
    SUBCASE("OpenAI") { check_strange_error(false); }
}

TEST_CASE("model streams: empty completed answers are errors") {
    SUBCASE("Claude") { check_empty_answer(true); }
    SUBCASE("OpenAI") { check_empty_answer(false); }
}

TEST_CASE("model streams: strict forms arrive before completion") {
    SUBCASE("Claude") { check_form(true); }
    SUBCASE("OpenAI") { check_form(false); }
}

TEST_CASE("model streams: one-byte SSE preserves UTF-8 and waits for completion") {
    SUBCASE("Claude") { check_stream(true, true); }
    SUBCASE("OpenAI") { check_stream(false, true); }
}

TEST_CASE("model streams: a stream cut after text is an error") {
    SUBCASE("Claude") { check_stream(true, false); }
    SUBCASE("OpenAI") { check_stream(false, false); }
}

TEST_CASE("model streams: an error after text is not retried") {
    SUBCASE("Claude") { check_stream(true, false, true); }
    SUBCASE("OpenAI") { check_stream(false, false, true); }
}

TEST_CASE("model streams: fragmented arguments make distinct complete tool calls") {
    SUBCASE("Claude") { check_tools(true); }
    SUBCASE("OpenAI") { check_tools(false); }
}

TEST_CASE("model streams: static instructions and tools survive successive calls") {
    SUBCASE("Claude") { check_stable_prefix(true); }
    SUBCASE("OpenAI") { check_stable_prefix(false); }
}

TEST_CASE("model streams: provider reasoning stays on its history entry") {
    SUBCASE("Claude") { check_reasoning(true); }
    SUBCASE("OpenAI") { check_reasoning(false); }
}

TEST_CASE("model streams: a message can include a picture") {
    SUBCASE("Claude") { check_picture(true); }
    SUBCASE("OpenAI") { check_picture(false); }
}

TEST_CASE("model streams: each agent keeps its own model settings") {
    SUBCASE("Claude") { check_agent_settings(true); }
    SUBCASE("OpenAI") { check_agent_settings(false); }
}

TEST_CASE("model streams: maker key is fixed for the model lifetime") {
    SUBCASE("Claude") { check_reload(true); }
    SUBCASE("OpenAI") { check_reload(false); }
}

TEST_CASE("model streams: maker key remains after the source is removed") {
    SUBCASE("Claude") { check_file_reload(true); }
    SUBCASE("OpenAI") { check_file_reload(false); }
}

TEST_CASE("model streams: authentication failures do not expose the credential") {
    SUBCASE("Claude") { check_failure(true, 0); }
    SUBCASE("OpenAI") { check_failure(false, 0); }
}

TEST_CASE("model streams: exhausted credit is not a rate-limit retry") {
    SUBCASE("Claude") { check_failure(true, 1); }
    SUBCASE("OpenAI") { check_failure(false, 1); }
}

TEST_CASE("model streams: overload is reported in plain words") {
    SUBCASE("Claude") { check_failure(true, 2); }
    SUBCASE("OpenAI") { check_failure(false, 2); }
}

TEST_CASE("model streams: retry a rate limit once after its delay") {
    SUBCASE("Claude") { check_rate_limit(true, false); }
    SUBCASE("OpenAI") { check_rate_limit(false, false); }
}

TEST_CASE("model streams: OpenAI millisecond retry delay is honored") {
    check_rate_limit(false, false, true);
}

TEST_CASE("model streams: repeated rate limits stop after one retry") {
    SUBCASE("Claude") { check_rate_limit(true, true); }
    SUBCASE("OpenAI") { check_rate_limit(false, true); }
}

TEST_CASE("model streams: twenty requests can all wait for a response") {
    SUBCASE("Claude") { check_twenty(true); }
    SUBCASE("OpenAI") { check_twenty(false); }
}

TEST_CASE("model streams: cancellation rejects a late server answer") {
    SUBCASE("Claude") { check_cancel(true); }
    SUBCASE("OpenAI") { check_cancel(false); }
}
