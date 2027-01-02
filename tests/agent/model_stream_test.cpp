#include <chrono>
#include <thread>
#include <utility>
#include <vector>

#include <curl/curl.h>
#include <doctest/doctest.h>

#include "agent/model.hpp"

using namespace dv::agents;

TEST_CASE("model streams: agent settings cannot name credentials or an address") {
    const auto restricted = []<typename S>() {
        return !requires(S value) { value.key_environment; } && !requires(S value) { value.key_file; } &&
               !requires(S value) { value.base_url; };
    };
    CHECK(restricted.template operator()<ModelSettings>());
}

TEST_CASE("model streams: maker routes are separate from saved settings") {
    ModelRoutes routes{{"fixture-claude", "http://127.0.0.1:1"}, {"fixture-openai", "http://127.0.0.1:2"}, "/a/board"};
    const auto encoded = encode_model_routes(routes);
    ModelRoutes decoded;
    REQUIRE(decode_model_routes(encoded, decoded));
    CHECK(decoded.claude.key == routes.claude.key);
    CHECK(decoded.claude.base_url == routes.claude.base_url);
    CHECK(decoded.openai.key == routes.openai.key);
    CHECK(decoded.openai.base_url == routes.openai.base_url);
    CHECK(decoded.folder == routes.folder);
    auto truncated = encoded;
    truncated.pop_back();
    CHECK_FALSE(decode_model_routes(truncated, decoded));
    ModelSettings settings;
    settings.provider = "claude";
    settings.model = "fixture-model";
    auto saved = encode_model_settings(settings);
    saved.push_back(std::byte{0});
    CHECK(model_factory()(saved) == nullptr);
}

TEST_CASE("model streams: asynchronous DNS uses no resolver worker thread") {
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    REQUIRE(info);
    CHECK(info->ares != nullptr);
}

TEST_CASE("model streams: defaults and agent settings make separate models") {
    ModelSettings defaults;
    defaults.provider = "claude";
    defaults.model = "default-model";
    auto factory = model_factory(defaults);
    CHECK(factory({}) != nullptr);
    ModelSettings own;
    own.provider = "openai";
    own.model = "own-model";
    const auto encoded = encode_model_settings(own);
    CHECK(factory(encoded) != nullptr);
    own.provider = "invalid";
    const auto invalid = encode_model_settings(own);
    CHECK(factory(invalid) == nullptr);
    CHECK(model_factory()({}) == nullptr);
}

TEST_CASE("model streams: a missing key reports an error without a network request") {
    auto check = [](std::unique_ptr<Model> (*maker)(ModelSettings, ModelRoute)) {
        ModelSettings settings;
        settings.model = "fixture-model";
        auto model = maker(std::move(settings), {});
        REQUIRE(model);
        ModelRequest request;
        request.input = 1;
        const auto call = model->start(request);
        REQUIRE(call);
        std::vector<ModelEvent> events;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (model->active() && std::chrono::steady_clock::now() < deadline) {
            auto next = model->poll();
            events.insert(events.end(), next.begin(), next.end());
            if (model->active()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        auto next = model->poll();
        events.insert(events.end(), next.begin(), next.end());
        REQUIRE_FALSE(model->active());
        REQUIRE(events.size() == 2);
        CHECK(events[0].call == call);
        CHECK(events[0].piece.kind == ModelEventKind::Error);
        CHECK(events[0].piece.text.find("key") != std::string::npos);
        CHECK(events[1].piece.kind == ModelEventKind::End);
    };
    SUBCASE("Claude") { check(claude_model); }
    SUBCASE("OpenAI") { check(openai_model); }
}

TEST_CASE("model streams: cancellation fences queued events") {
    auto check = [](std::unique_ptr<Model> (*maker)(ModelSettings, ModelRoute)) {
        ModelSettings settings;
        settings.model = "fixture-model";
        auto model = maker(std::move(settings), {});
        REQUIRE(model);
        const auto call = model->start(ModelRequest{});
        REQUIRE(call);
        model->cancel(call);
        CHECK(model->poll().empty());
        CHECK_FALSE(model->active());
    };
    SUBCASE("Claude") { check(claude_model); }
    SUBCASE("OpenAI") { check(openai_model); }
}
