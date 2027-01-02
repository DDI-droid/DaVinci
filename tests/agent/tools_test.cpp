#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "davinci/payloads.hpp"
#include "played_model.hpp"

using namespace agent_board;

TEST_CASE("agent tools: clang_repl reports an error and accepts a repair") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) agent = id;
    });
    REQUIRE(agent);
    const auto call = [](const std::string& code) {
        return nlohmann::json{{"name", "clang_repl"}, {"arguments", {{"code", code}}}}.dump();
    };
    agents::ModelScript script;
    script.calls = {
        {{0, agents::ModelEventKind::Tool, {}, call("this is not C++;")}},
        {{0, agents::ModelEventKind::Tool, {}, call(system_snippet("tool_repair", board.counted, "r->hz = 42;"))}}
    };
    const auto encoded = agents::encode_script(script);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(encoded.data(), encoded.size(), board.world->step_number());
    board.world->set(agent, identity);
    REQUIRE(agents::send(*board.world, agent, board.counted, "compile then fix it"));
    std::vector<std::string> results;
    REQUIRE(board.step_until([&] {
        results.clear();
        const auto* history = board.world->get<agents::History>(agent);
        if (!history) return false;
        for (Id id = history->last; id;) {
            const auto* entry = board.world->get<agents::Entry>(id);
            if (!entry) return false;
            if (entry->kind == uint8_t(agents::Kind::Result)) {
                const auto* body = board.world->payloads().get(entry->text);
                if (!body) return false;
                results.emplace_back(reinterpret_cast<const char*>(body->data()), body->size());
            }
            id = entry->previous;
        }
        return results.size() >= 2;
    }));
    std::reverse(results.begin(), results.end());
    REQUIRE(results[0].find("unavailable") == std::string::npos);
    CHECK(results[0].find("error") != std::string::npos);
    CHECK(results[1].find("tool_repair") != std::string::npos);
    CHECK(board.step_until([&] { return board.count() == 42; }));
}

TEST_CASE("agent tools: a missing file returns an error to the calling model") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) agent = id;
    });
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"missing-tool-test-file"}})"}}};
    const auto encoded = agents::encode_script(script);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(encoded.data(), encoded.size(), board.world->step_number());
    board.world->set(agent, identity);
    REQUIRE(agents::send(*board.world, agent, board.counted, "read the missing file"));
    uint64_t tool_call = 0, result_call = 0;
    std::string result;
    const auto seen = [&] {
        const auto* history = board.world->get<agents::History>(agent);
        if (!history) return false;
        for (Id id = history->last; id;) {
            const auto* entry = board.world->get<agents::Entry>(id);
            if (!entry) return false;
            const auto* body = board.world->payloads().get(entry->text);
            if (!body) return false;
            const std::string text(reinterpret_cast<const char*>(body->data()), body->size());
            if (entry->kind == uint8_t(agents::Kind::Tool)) tool_call = entry->call;
            if (entry->kind == uint8_t(agents::Kind::Result)) { result_call = entry->call; result = text; }
            id = entry->previous;
        }
        return tool_call && result_call;
    };
    REQUIRE(board.step_until(seen));
    CHECK(result_call == tool_call);
    CHECK_FALSE(result.empty());
    CHECK(result.find("unavailable") == std::string::npos);
}

TEST_CASE("agent tools: write creates a board file") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) agent = id;
    });
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, R"({"name":"write","arguments":{"file_path":"tools-output.txt","content":"saved content"}})"}}};
    const auto encoded = agents::encode_script(script);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(encoded.data(), encoded.size(), board.world->step_number());
    board.world->set(agent, identity);
    REQUIRE(agents::send(*board.world, agent, board.counted, "write the file"));
    REQUIRE(board.step_until([&] {
        const auto* history = board.world->get<agents::History>(agent);
        if (!history) return false;
        for (Id id = history->last; id;) {
            const auto* entry = board.world->get<agents::Entry>(id);
            if (!entry) return false;
            if (entry->kind == uint8_t(agents::Kind::Result)) return true;
            id = entry->previous;
        }
        return false;
    }));
    std::ifstream file(board.dir.path + "/tools-output.txt");
    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK((file.good() || file.eof()));
    CHECK(content == "saved content");
}

TEST_CASE("agent tools: send delivers to a child agent") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    Id main;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) main = id;
    });
    REQUIRE(main);
    const Id child = board.world->create(main, agents::Identity{});
    agents::ModelScript script;
    const std::string call = R"({"name":"send","arguments":{"agent":)" + std::to_string(child.v) + R"(,"text":"hello child"}})";
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, call}}};
    const auto encoded = agents::encode_script(script);
    auto identity = *board.world->get<agents::Identity>(main);
    identity.model = board.world->payloads().put(encoded.data(), encoded.size(), board.world->step_number());
    board.world->set(main, identity);
    REQUIRE(agents::send(*board.world, main, board.counted, "send to the child"));
    REQUIRE(board.step_until([&] {
        const auto* history = board.world->get<agents::History>(child);
        if (!history || !history->last) return false;
        const auto* entry = board.world->get<agents::Entry>(history->last);
        if (!entry || entry->from != main || entry->kind != uint8_t(agents::Kind::Message)) return false;
        const auto* body = board.world->payloads().get(entry->text);
        return body && std::string(reinterpret_cast<const char*>(body->data()), body->size()) == "hello child";
    }));
}

TEST_CASE("agent tools: stop signals a child agent") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    Id main;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) main = id;
    });
    REQUIRE(main);
    const Id child = board.world->create(main, agents::Identity{});
    agents::ModelScript script;
    const std::string call = R"({"name":"stop","arguments":{"agent":)" + std::to_string(child.v) + "}}";
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, call}}};
    const auto encoded = agents::encode_script(script);
    auto identity = *board.world->get<agents::Identity>(main);
    identity.model = board.world->payloads().put(encoded.data(), encoded.size(), board.world->step_number());
    board.world->set(main, identity);
    REQUIRE(agents::send(*board.world, main, board.counted, "stop the child"));
    REQUIRE(board.step_until([&] {
        const auto* history = board.world->get<agents::History>(child);
        return history && history->stopped && history->stops > 0;
    }));
}
