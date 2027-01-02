#include <algorithm>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <nlohmann/json.hpp>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "agent/file_enclosure.hpp"
#include "davinci/payloads.hpp"
#include "played_model.hpp"

#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace agent_board;

namespace {
std::vector<std::string> tool_results(World& w, Id agent) {
    std::vector<std::string> results;
    const auto* history = w.get<agents::History>(agent);
    if (!history) return results;
    for (Id id = history->last; id;) {
        const auto* entry = w.get<agents::Entry>(id);
        if (!entry) break;
        if (entry->kind == uint8_t(agents::Kind::Result)) {
            const auto* body = w.payloads().get(entry->text);
            if (!body) break;
            results.emplace_back(reinterpret_cast<const char*>(body->data()), body->size());
        }
        id = entry->previous;
    }
    std::reverse(results.begin(), results.end());
    return results;
}

Id scripted_agent(AgentBoard& board, const agents::ModelScript& script) {
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) agent = id;
    });
    if (!agent) return {};
    const auto encoded = agents::encode_script(script);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(encoded.data(), encoded.size(), board.world->step_number());
    board.world->set(agent, identity);
    return agent;
}
} // namespace

#ifdef __linux__
TEST_CASE("agent tools: file enclosure denies traversal, symlinks and truncation outside the board") {
    ScratchDir board, private_dir;
    const std::string local = board.path + "/local";
    const std::string outside = private_dir.path + "/secret";
    const std::string link = board.path + "/link";
    const std::string traversal = board.path + "/../" + private_dir.path.substr(private_dir.path.rfind('/') + 1) + "/secret";
    { std::ofstream file(outside); file << "private"; }
    REQUIRE(symlink(outside.c_str(), link.c_str()) == 0);
    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        if (!agents::enclose_file_worker(board.path.c_str())) _exit(1);
        int fd = open(local.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0) _exit(2);
        close(fd);
        fd = open(outside.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) _exit(3);
        fd = open(link.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) _exit(4);
        fd = open(traversal.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) _exit(5);
        if (truncate(outside.c_str(), 0) == 0) _exit(6);
        _exit(0);
    }
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    std::ifstream file(outside);
    std::string content;
    file >> content;
    CHECK(content == "private");
}
#endif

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

TEST_CASE("agent tools: bash executes inside the board folder") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, R"({"name":"bash","arguments":{"command":"printf hello-from-bash"}})"}}};
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "run the command"));
    REQUIRE(board.step_until([&] { return !tool_results(*board.world, agent).empty(); }));
    const auto results = tool_results(*board.world, agent);
    CHECK(results[0].find("hello-from-bash") != std::string::npos);
    CHECK(results[0].find("unavailable") == std::string::npos);
}

TEST_CASE("agent tools: bash retains the folder but not shell variables") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    agents::ModelScript script;
    script.calls = {
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"bash","arguments":{"command":"mkdir subdir && cd subdir && export TEST_SHELL_VAR=present && pwd"}})"}},
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"bash","arguments":{"command":"pwd; printf ' variable=%s' ${TEST_SHELL_VAR-unset}"}})"}}
    };
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "check shell state"));
    REQUIRE(board.step_until([&] { return tool_results(*board.world, agent).size() >= 2; }));
    const auto results = tool_results(*board.world, agent);
    CHECK(results[0].find("subdir") != std::string::npos);
    CHECK(results[1].find("subdir") != std::string::npos);
    CHECK(results[1].find("variable=unset") != std::string::npos);
}

#ifdef __linux__
TEST_CASE("agent tools: bash child processes cannot read or write outside the board") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    ScratchDir private_dir;
    const std::string secret = private_dir.path + "/secret", escaped = private_dir.path + "/escaped";
    { std::ofstream file(secret); file << "bash-private-secret"; }
    REQUIRE(symlink(secret.c_str(), (board.dir.path + "/symlink").c_str()) == 0);
    const std::string command = "printf bash-sandbox-ready; cat " + secret + " symlink; sh -c 'sh -c \"printf escaped > " + escaped + "\"'";
    nlohmann::json call = {{"name", "bash"}, {"arguments", {{"command", command}}}};
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, call.dump()}}};
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "run sandbox probe"));
    REQUIRE(board.step_until([&] { return !tool_results(*board.world, agent).empty(); }));
    const auto results = tool_results(*board.world, agent);
    CHECK(results[0].find("bash-sandbox-ready") != std::string::npos);
    CHECK(results[0].find("bash-private-secret") == std::string::npos);
    CHECK_FALSE(std::filesystem::exists(escaped));
}
#endif

TEST_CASE("agent tools: edit a file after reading it") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    { std::ofstream file(board.dir.path + "/edit-tool.txt"); file << "before\n"; }
    agents::ModelScript script;
    script.calls = {
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"edit-tool.txt"}})"}},
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"edit","arguments":{"file_path":"edit-tool.txt","old_string":"before","new_string":"after"}})"}}
    };
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "read and edit the file"));
    REQUIRE(board.step_until([&] { return tool_results(*board.world, agent).size() >= 2; }));
    const auto results = tool_results(*board.world, agent);
    CHECK(results[0].find("before") != std::string::npos);
    CHECK(results[1].find("unavailable") == std::string::npos);
    std::ifstream file(board.dir.path + "/edit-tool.txt");
    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(content == "after\n");
}

TEST_CASE("agent tools: edit rejects overlapping matches") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    { std::ofstream file(board.dir.path + "/overlap.txt"); file << "aaaa"; }
    agents::ModelScript script;
    script.calls = {
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"overlap.txt"}})"}},
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"edit","arguments":{"file_path":"overlap.txt","old_string":"aaa","new_string":"x"}})"}}
    };
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "edit the file"));
    REQUIRE(board.step_until([&] { return tool_results(*board.world, agent).size() >= 2; }));
    const auto results = tool_results(*board.world, agent);
    CHECK(results[1].find("not unique") != std::string::npos);
    std::ifstream file(board.dir.path + "/overlap.txt");
    std::string content;
    file >> content;
    CHECK(content == "aaaa");
}

TEST_CASE("agent tools: two file calls from one answer both finish") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    { std::ofstream file(board.dir.path + "/one.txt"); file << "first-file"; }
    { std::ofstream file(board.dir.path + "/two.txt"); file << "second-file"; }
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"one.txt"}})"},
                     {0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"two.txt"}})"}}};
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "read both"));
    REQUIRE(board.step_until([&] { return tool_results(*board.world, agent).size() >= 2; }));
    const auto results = tool_results(*board.world, agent);
    const std::string combined = results[0] + results[1];
    CHECK(combined.find("first-file") != std::string::npos);
    CHECK(combined.find("second-file") != std::string::npos);
}

TEST_CASE("agent tools: writing an existing unread file is denied") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    { std::ofstream file(board.dir.path + "/unread.txt"); file << "original"; }
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, R"({"name":"write","arguments":{"file_path":"unread.txt","content":"changed"}})"}}};
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "write the file"));
    REQUIRE(board.step_until([&] { return !tool_results(*board.world, agent).empty(); }));
    const auto results = tool_results(*board.world, agent);
    CHECK(results[0].find("read") != std::string::npos);
    CHECK(results[0].find("unavailable") == std::string::npos);
    std::ifstream file(board.dir.path + "/unread.txt");
    std::string content;
    file >> content;
    CHECK(content == "original");
}

#ifdef __linux__
TEST_CASE("agent tools: file tools reject a fifo without blocking") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    REQUIRE(mkfifo((board.dir.path + "/pipe").c_str(), 0600) == 0);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"pipe"}})"}}};
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "read the pipe"));
    REQUIRE(board.step_until([&] { return !tool_results(*board.world, agent).empty(); }));
    const auto results = tool_results(*board.world, agent);
    CHECK(results[0].find("Error") != std::string::npos);
}

TEST_CASE("agent tools: file reads deny links to outside the board") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    AgentBoard board(settings);
    REQUIRE(board.attach());
    ScratchDir private_dir;
    const std::string secret = private_dir.path + "/secret";
    { std::ofstream file(secret); file << "outside-secret-value"; }
    REQUIRE(symlink(secret.c_str(), (board.dir.path + "/symlink").c_str()) == 0);
    REQUIRE(link(secret.c_str(), (board.dir.path + "/hardlink").c_str()) == 0);
    agents::ModelScript script;
    script.calls = {
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"symlink"}})"}},
        {{0, agents::ModelEventKind::Tool, {}, R"({"name":"read","arguments":{"file_path":"hardlink"}})"}}
    };
    const Id agent = scripted_agent(board, script);
    REQUIRE(agent);
    REQUIRE(agents::send(*board.world, agent, board.counted, "read both files"));
    REQUIRE(board.step_until([&] { return tool_results(*board.world, agent).size() >= 2; }));
    const auto results = tool_results(*board.world, agent);
    for (const auto& result : results) {
        CHECK(result.find("outside-secret-value") == std::string::npos);
        CHECK(result.find("Error:") != std::string::npos);
        CHECK(result.find("unavailable") == std::string::npos);
    }
}
#endif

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
