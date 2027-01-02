#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <optional>
#include <sstream>
#include <thread>
#include <doctest/doctest.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "agent/child_process.hpp"
#include "agent/model.hpp"
#include "played_model.hpp"
#include "model_server.hpp"
#include "model_tool_streams.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/payloads.hpp"

using namespace agent_board;

namespace dv::agents {

static std::optional<std::vector<Line>> history(World& w, Id entity) {
    const History* value = w.get<History>(entity);
    const History snapshot = value ? *value : History{};
    std::vector<Line> entries;
    Payloads::For needed(w.payloads(), entity);
    Id next = snapshot.last;
    for (uint64_t i = 0; i < snapshot.count; ++i) {
        const Entry* value = w.get<Entry>(next);
        if (!value) return {};
        const Entry entry = *value;
        const PayloadBytes* bytes = w.payloads().fetch(entry.text, w.step_number());
        if (!bytes) return {};
        Line line{entry.previous, entry.from, entry.call, entry.kind, {}};
        if (!bytes->empty()) line.text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        entries.push_back(std::move(line));
        next = entry.previous;
    }
    if (next) return {};
    std::reverse(entries.begin(), entries.end());
    return entries;
}

static std::optional<std::vector<Line>> conversation(World& w, Id entity) {
    auto entries = history(w, entity);
    if (!entries) return {};
    std::erase_if(*entries, [](const auto& entry) { return entry.kind != uint8_t(Kind::Said) && entry.kind != uint8_t(Kind::Heard); });
    return entries;
}

} // namespace dv::agents

namespace {
HostSettings fake_settings() {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    return settings;
}
}

struct FakeBoard : agent_board::AgentBoard {
    FakeBoard() : agent_board::AgentBoard(fake_settings()) {}
};

namespace {

Id agent_for(FakeBoard& b, Id ipad = {}) {
    Id found;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (identity.ipad == ipad) found = id; });
    return found;
}

void play(FakeBoard& b, Id agent, const agents::ModelScript& script) {
    const auto bytes = agents::encode_script(script);
    const Hash128 hash = b.world->payloads().put(bytes.data(), bytes.size(), b.world->step_number());
    auto identity = *b.world->get<agents::Identity>(agent);
    identity.model = hash;
    b.world->set(agent, identity);
}

bool has_text(FakeBoard& b, Id agent, const std::string& text) {
    const auto entries = agents::history(*b.world, agent);
    return entries && std::any_of(entries->begin(), entries->end(), [&](const auto& entry) { return entry.text == text; });
}

bool has_kind(FakeBoard& b, Id agent, agents::Kind kind) {
    const auto entries = agents::history(*b.world, agent);
    return entries && std::any_of(entries->begin(), entries->end(), [&](const auto& entry) { return entry.kind == uint8_t(kind); });
}

struct MakerEnvironment {
    ScratchDir disk;
    std::vector<std::pair<std::string, std::optional<std::string>>> old;
    MakerEnvironment(const char* variable, const std::string& address) {
        const std::string path = disk.path + "/maker-key";
        { std::ofstream file(path); const char* key = std::getenv(variable); if (key) file << key; }
        chmod(path.c_str(), 0600);
        for (const auto& [name, value] : std::vector<std::pair<std::string, std::string>>{
                 {"DV_CLAUDE_KEY_FILE", path}, {"DV_CLAUDE_BASE_URL", address}}) {
            const char* previous = std::getenv(name.c_str());
            old.emplace_back(name, previous ? std::optional<std::string>(previous) : std::nullopt);
            setenv(name.c_str(), value.c_str(), 1);
        }
    }
    ~MakerEnvironment() {
        for (const auto& [name, value] : old) {
            if (value) setenv(name.c_str(), value->c_str(), 1);
            else unsetenv(name.c_str());
        }
    }
};

bool trace(const std::string& path, uint64_t turn, uint64_t& ns, size_t& conversations) {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream row(line);
        std::string kind;
        uint64_t time = 0, seen = 0;
        size_t count = 0;
        if (row >> kind >> time >> seen >> count && kind == "start" && seen == turn) {
            ns = time;
            conversations = count;
            return true;
        }
    }
    return false;
}

size_t trace_count(const std::string& path, const std::string& kind, uint64_t input, uint64_t field = 0) {
    std::ifstream in(path);
    std::string line;
    size_t count = 0;
    while (std::getline(in, line)) {
        std::istringstream row(line);
        std::string tag;
        uint64_t a = 0, b = 0;
        if (!(row >> tag >> a >> b) || tag != kind) continue;
        if (kind == "start" ? b == input : a == input && b == field) ++count;
    }
    return count;
}

uint64_t last_push(World& w, const std::string& name) {
    for (const auto& system : w.systems()) if (system.name == name) return system.last_push;
    return 0;
}

#if defined(__linux__)
struct ProcUsage { uint64_t resident = 0, ticks = 0; };

ProcUsage usage(pid_t pid) {
    ProcUsage result;
    std::ifstream statm("/proc/" + std::to_string(pid) + "/statm");
    uint64_t pages = 0, resident = 0;
    statm >> pages >> resident;
    result.resident = resident * uint64_t(sysconf(_SC_PAGESIZE));
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    std::getline(stat, line);
    const size_t end = line.rfind(')');
    if (end == std::string::npos) return result;
    std::istringstream fields(line.substr(end + 2));
    std::string field;
    for (int i = 0; i <= 12 && fields >> field; ++i)
        if (i == 11 || i == 12) result.ticks += std::stoull(field);
    return result;
}
#endif

} // namespace

#if defined(__linux__)
TEST_CASE("agent loop: node children do not inherit the model key filename") {
    struct Environment {
        std::vector<std::pair<std::string, std::optional<std::string>>> old;
        void set(const char* name, const char* value) {
            const char* previous = std::getenv(name);
            old.emplace_back(name, previous ? std::optional<std::string>(previous) : std::nullopt);
            setenv(name, value, 1);
        }
        ~Environment() {
            for (const auto& [name, value] : old) {
                if (value) setenv(name.c_str(), value->c_str(), 1);
                else unsetenv(name.c_str());
            }
        }
    } environment;
    environment.set("DV_CLAUDE_KEY_FILE", "/fixture-only");
    std::string error;
    auto child = dv::code_process::ChildProcess::start(
        {"/bin/sh", "-c", "test -z \"${DV_CLAUDE_KEY_FILE+x}\""}, {}, &error);
    REQUIRE_MESSAGE(child, error);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (child->alive() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE_FALSE(child->alive());
    const int status = child->end();
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}
#endif

TEST_CASE("agent loop: a maker file accessible to others is refused") {
    ScratchDir disk;
    const std::string path = disk.path + "/maker-key";
    { std::ofstream file(path); file << "fixture-only\n"; }
    REQUIRE(chmod(path.c_str(), 0644) == 0);
    const char* previous = std::getenv("DV_CLAUDE_KEY_FILE");
    const std::optional<std::string> saved = previous ? std::optional<std::string>(previous) : std::nullopt;
    setenv("DV_CLAUDE_KEY_FILE", path.c_str(), 1);
    HostSettings settings = test_settings();
    if (saved) setenv("DV_CLAUDE_KEY_FILE", saved->c_str(), 1);
    else unsetenv("DV_CLAUDE_KEY_FILE");
    agent_board::AgentBoard board(std::move(settings));
    REQUIRE(board.attach());
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (!identity.ipad) agent = id; });
    REQUIRE(agent);
    agents::ModelSettings model;
    model.provider = "claude";
    model.model = "fixture-model";
    const auto bytes = agents::encode_model_settings(model);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(bytes.data(), bytes.size(), board.world->step_number());
    board.world->set(agent, identity);
    REQUIRE(agents::send(*board.world, agent, board.counted, "hello"));
    REQUIRE(board.step_until([&] {
        const auto entries = agents::history(*board.world, agent);
        return entries && std::any_of(entries->begin(), entries->end(), [](const auto& entry) {
            return entry.kind == uint8_t(agents::Kind::Error) && entry.text.find("owner") != std::string::npos;
        });
    }));
}

TEST_CASE("agent loop: real process takes its model defaults at startup") {
    struct Environment {
        std::vector<std::pair<std::string, std::optional<std::string>>> old;
        void set(const char* name, const std::string& value) {
            const char* previous = std::getenv(name);
            old.emplace_back(name, previous ? std::optional<std::string>(previous) : std::nullopt);
            setenv(name, value.c_str(), 1);
        }
        ~Environment() {
            for (const auto& [name, value] : old) {
                if (value) setenv(name.c_str(), value->c_str(), 1);
                else unsetenv(name.c_str());
            }
        }
    } environment;
    constexpr const char* fixture_variable = "DV_DEFAULT_MODEL_FIXTURE_AUTH_ONLY";
    const std::string answer =
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_default\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"model\":\"fixture-model\",\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"hello\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    model_test::Server server(std::vector<model_test::Reply>{{answer, 200, {}, false}, {answer, 200, {}, false}});
    REQUIRE(server.ready());
    environment.set(fixture_variable, std::to_string(getpid()));
    environment.set("DV_MODEL_PROVIDER", "claude");
    environment.set("DV_MODEL_NAME", "fixture-default");
    environment.set("DV_MODEL_EFFORT", "low");
    environment.set("DV_MODEL_INSTRUCTIONS", "Use the supplied defaults.");
    environment.set("DV_MODEL_TOOLS", "[]");
    MakerEnvironment maker(fixture_variable, server.url());
    HostSettings node_settings = test_settings();
    environment.set("DV_CLAUDE_BASE_URL", "http://127.0.0.1:1");
    agent_board::AgentBoard board(std::move(node_settings));
    REQUIRE(board.attach());
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (!identity.ipad) agent = id; });
    REQUIRE(agent);
    CHECK_FALSE(board.world->get<agents::Identity>(agent)->model);
    server.release();
    REQUIRE(agents::send(*board.world, agent, board.counted, "hello with defaults"));
    REQUIRE(board.step_until([&] { return server.received() >= 1; }));
    const auto captured = server.request(0);
    const auto body = captured.body;
    const bool maker_key_arrived = captured.headers.find("x-api-key: " + std::to_string(getpid()) + "\r\n") != std::string::npos;
    CHECK(maker_key_arrived);
    CHECK(body.find("fixture-default") != std::string::npos);
    CHECK(body.find("Use the supplied defaults.") != std::string::npos);
    CHECK(body.find("hello with defaults") != std::string::npos);
    REQUIRE(board.step_until([&] {
        const auto entries = agents::history(*board.world, agent);
        return entries && std::any_of(entries->begin(), entries->end(), [](const auto& entry) { return entry.kind == uint8_t(agents::Kind::End); });
    }));
    agents::ModelSettings settings;
    settings.provider = "claude";
    settings.model = "fixture-override";
    settings.instructions = "Use the agent's own settings.";
    const auto bytes = agents::encode_model_settings(settings);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(bytes.data(), bytes.size(), board.world->step_number());
    board.world->set(agent, identity);
    REQUIRE(agents::send(*board.world, agent, board.counted, "hello with override"));
    REQUIRE(board.step_until([&] { return server.received() >= 2; }));
    const auto overridden = server.request(1).body;
    CHECK(overridden.find("fixture-override") != std::string::npos);
    CHECK(overridden.find("Use the agent's own settings.") != std::string::npos);
    CHECK(overridden.find("hello with override") != std::string::npos);
}

TEST_CASE("agent loop: real model process receives tool results and finishes") {
    constexpr const char* variable = "DV_AGENT_PROCESS_FIXTURE_AUTH_ONLY";
    struct Environment {
        const char* name;
        explicit Environment(const char* value) : name(value) { setenv(name, std::to_string(getpid()).c_str(), 1); }
        ~Environment() { unsetenv(name); }
    } environment(variable);
    const std::string answer =
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_done\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"model\":\"fixture-model\",\"stop_reason\":null,\"stop_sequence\":null,\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"tool work finished\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\",\"stop_sequence\":null},\"usage\":{\"output_tokens\":3}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
    model_test::Server server(std::vector<model_test::Reply>{{model_test::claude_tool_with_reasoning(), 200, {}, false}, {answer, 200, {}, false}});
    REQUIRE(server.ready());
    agents::ModelSettings settings;
    settings.provider = "claude";
    settings.model = "fixture-model";
    settings.instructions = "You are a test agent.";
    settings.tools_json = R"([{"name":"first","description":"first tool","input_schema":{"type":"object","properties":{"n":{"type":"number"}}}},{"name":"second","description":"second tool","input_schema":{"type":"object","properties":{"n":{"type":"number"}}}}])";
    MakerEnvironment maker(variable, server.url());
    const auto bytes = agents::encode_model_settings(settings);
    REQUIRE_FALSE(bytes.empty());
    agent_board::AgentBoard board;
    REQUIRE(board.attach());
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (!identity.ipad) agent = id; });
    REQUIRE(agent);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(bytes.data(), bytes.size(), board.world->step_number());
    board.world->set(agent, identity);
    server.release();
    const auto message_time = std::chrono::steady_clock::now();
    REQUIRE(agents::send(*board.world, agent, board.counted, "please call the tool"));
    std::vector<uint64_t> calls;
    REQUIRE(board.step_until([&] {
        const auto entries = agents::history(*board.world, agent);
        if (!entries) return false;
        calls.clear();
        bool ended = false;
        for (const auto& entry : *entries) {
            if (entry.kind == uint8_t(agents::Kind::Tool)) calls.push_back(entry.call);
            if (entry.kind == uint8_t(agents::Kind::End)) ended = true;
        }
        return calls.size() == 1 && ended;
    }));
    REQUIRE(server.received() >= 1);
    const auto first_byte = server.request(0).first_byte;
    REQUIRE(first_byte >= message_time);
    std::printf("agent model send_to_http_first_byte_ms=%.3f\n", std::chrono::duration<double, std::milli>(first_byte - message_time).count());
    const pid_t child = board.code_process_controller->host().agent_process().pid();
    REQUIRE(child > 0);
    REQUIRE(kill(child, SIGSTOP) == 0);
    int status = 0;
    REQUIRE(waitpid(child, &status, WUNTRACED) == child);
    REQUIRE(WIFSTOPPED(status));
    REQUIRE(agents::send(*board.world, agent, board.other, "result first", calls[0], uint8_t(agents::Kind::Result)));
    board.world->step();
    REQUIRE(kill(child, SIGKILL) == 0);
    REQUIRE(board.step_until([&] {
        const auto entries = agents::history(*board.world, agent);
        return entries && std::any_of(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "tool work finished"; });
    }));
    REQUIRE(server.received() == 2);
    const auto second = server.request(1).body;
    CHECK(second.find("tool_a") != std::string::npos);
    CHECK(second.find("fixture-signature") != std::string::npos);
    CHECK(second.find("result first") != std::string::npos);
}

#if defined(__linux__)
TEST_CASE("agent loop: measure real model request and streamed piece cost") {
    constexpr const char* variable = "DV_AGENT_COST_FIXTURE_AUTH_ONLY";
    struct Environment {
        const char* name;
        explicit Environment(const char* value) : name(value) { setenv(name, std::to_string(getpid()).c_str(), 1); }
        ~Environment() { unsetenv(name); }
    } environment(variable);
    model_test::Reply reply;
    const std::string start =
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_cost\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"model\":\"fixture-model\",\"stop_reason\":null,\"stop_sequence\":null,\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n";
    constexpr size_t pieces = 12;
    for (size_t i = 0; i < pieces; ++i) {
        std::string chunk = i == 0 ? start : "";
        chunk += "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"piece\"}}\n\n";
        if (i + 1 == pieces) chunk +=
            "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\",\"stop_sequence\":null},\"usage\":{\"output_tokens\":12}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
        reply.chunks.push_back(std::move(chunk));
    }
    model_test::Server server(std::vector<model_test::Reply>{reply});
    REQUIRE(server.ready());
    agents::ModelSettings settings;
    settings.provider = "claude";
    settings.model = "fixture-model";
    settings.instructions = "You are a test agent.";
    MakerEnvironment maker(variable, server.url());
    const auto bytes = agents::encode_model_settings(settings);
    REQUIRE_FALSE(bytes.empty());
    agent_board::AgentBoard board;
    REQUIRE(board.attach());
    Id agent;
    board.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (!identity.ipad) agent = id; });
    REQUIRE(agent);
    auto identity = *board.world->get<agents::Identity>(agent);
    identity.model = board.world->payloads().put(bytes.data(), bytes.size(), board.world->step_number());
    board.world->set(agent, identity);
    const pid_t child = board.code_process_controller->host().agent_process().pid();
    REQUIRE(child > 0);
    clockid_t clock{};
    REQUIRE(clock_getcpuclockid(child, &clock) == 0);
    auto cpu_ns = [&] {
        timespec value{};
        REQUIRE(clock_gettime(clock, &value) == 0);
        return int64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
    };
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::string info;
    while (std::getline(cpuinfo, info)) {
        if (info.rfind("model name", 0) == 0 || info.rfind("Hardware", 0) == 0 || info.rfind("CPU part", 0) == 0) {
            std::printf("agent model machine: %s\n", info.c_str());
            break;
        }
    }
    server.release();
    const auto message_time = std::chrono::steady_clock::now();
    REQUIRE(agents::send(*board.world, agent, board.counted, "measure"));
    REQUIRE(board.step_until([&] { return server.received() == 1; }));
    const auto first_byte = server.request(0).first_byte;
    REQUIRE(first_byte >= message_time);
    std::printf("agent model send_to_http_first_byte_ms=%.3f\n", std::chrono::duration<double, std::milli>(first_byte - message_time).count());
    for (size_t i = 0; i < pieces; ++i) {
        const int64_t before = cpu_ns();
        server.release_chunks(i + 1);
        REQUIRE(board.step_until([&] {
            const auto entries = agents::history(*board.world, agent);
            return entries && size_t(std::count_if(entries->begin(), entries->end(), [](const auto& entry) {
                return entry.kind == uint8_t(agents::Kind::Answer) && entry.text == "piece";
            })) == i + 1;
        }));
        const int64_t spent = cpu_ns() - before;
        CHECK(spent >= 0);
        std::printf("agent model streamed_piece=%zu agent_cpu_us=%.3f\n", i + 1, double(spent) / 1000.0);
    }
}
#endif

TEST_CASE("agent loop: played model keeps snapshots and returns late pieces after cancellation") {
    agents::ModelScript script;
    script.late_after_cancel = true;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "one"}}, {{0, agents::ModelEventKind::Speech, {}, "two"}}};
    const auto bytes = agents::encode_script(script);
    agents::ModelScript read;
    REQUIRE(agents::decode_script(bytes, read));
    auto model = agents::played_model(std::move(read));
    agents::ModelRequest request;
    request.input = 1;
    const uint64_t first = model->start(request);
    request.input = 2;
    const uint64_t second = model->start(request);
    model->cancel(first);
    const auto events = model->poll();
    REQUIRE(events.size() == 4);
    CHECK(events[0].call == first);
    CHECK(events[0].request->input == 1);
    CHECK(events[2].request->input == 2);
    CHECK(events[0].piece.text == "one");
    CHECK(events[2].call == second);
    CHECK(events[2].piece.text == "two");
    CHECK_FALSE(model->active());
}

TEST_CASE("agent loop: the played model streams delayed pieces and errors") {
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "one"}, {20, agents::ModelEventKind::Error, {}, "failed"},
                     {40, agents::ModelEventKind::Text, {}, "after"}}};
    auto model = agents::played_model(std::move(script));
    REQUIRE(model->start(agents::ModelRequest{}));
    std::vector<agents::ModelEvent> events;
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (model->active() && std::chrono::steady_clock::now() < until) {
        auto next = model->poll();
        events.insert(events.end(), next.begin(), next.end());
        if (model->active()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE_FALSE(model->active());
    REQUIRE(events.size() == 4);
    CHECK(events[0].piece.text == "one");
    CHECK(events[1].piece.kind == agents::ModelEventKind::Error);
    CHECK(events[1].piece.text == "failed");
    CHECK(events[2].piece.text == "after");
    CHECK(events[3].piece.kind == agents::ModelEventKind::End);
}

TEST_CASE("agent loop: print idle board costs and send to model start") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 19;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id main = agent_for(b), interaction = agent_for(b, ipad);
    REQUIRE(main);
    REQUIRE(interaction);
    REQUIRE(b.step_until([&] {
        unsigned pulled = 0;
        for (const auto& system : b.world->systems())
            if ((system.name == "system_main_board_agent" || system.name == "system_ipad_" + std::to_string(ipad.device()) + "_interaction_agent") && system.last_pull) ++pulled;
        return pulled == 2;
    }));
    const pid_t child = b.code_process_controller->host().agent_process().pid();
    REQUIRE(child > 0);
#if defined(__linux__)
    const ProcUsage board_before = usage(getpid()), child_before = usage(child);
    const auto began = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - began < std::chrono::seconds(1)) {
        b.step();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    const ProcUsage board_after = usage(getpid()), child_after = usage(child);
    REQUIRE(board_after.resident > 0);
    REQUIRE(child_after.resident > 0);
    const double ticks = double(sysconf(_SC_CLK_TCK));
    std::printf("agent idle: board_rss_bytes=%llu agent_rss_bytes=%llu board_cpu_ms=%.3f agent_cpu_ms=%.3f\n",
                (unsigned long long)board_after.resident, (unsigned long long)child_after.resident,
                double(board_after.ticks - board_before.ticks) * 1000 / ticks, double(child_after.ticks - child_before.ticks) * 1000 / ticks);
#endif
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "ready"}}};
    script.trace_file = b.dir.path + "/latency-trace";
    play(b, main, script);
    const auto sent = std::chrono::steady_clock::now().time_since_epoch();
    REQUIRE(agents::send(*b.world, main, interaction, "start"));
    uint64_t started = 0;
    size_t conversations = 0;
    REQUIRE(b.step_until([&] { return trace(script.trace_file, 1, started, conversations); }));
    const auto sent_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(sent).count();
    std::printf("agent send_to_model_start_ms=%.3f\n", (double(started) - double(sent_ns)) / 1e6);
}

TEST_CASE("agent loop: print normal-use costs with ten thousand history entries") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    Id last;
    const Hash128 text = b.world->payloads().put("earlier", 7, b.world->step_number());
    for (uint64_t i = 0; i < 10000; ++i)
        last = b.world->create(agent, agents::Entry{last, agent, i + 1, text, uint8_t(agents::Kind::Answer)});
    b.world->set(agent, agents::History{last, 10000});
    b.world->step();
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    agents::ModelScript script;
    script.trace_file = b.dir.path + "/long-history-trace";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "warm answer"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "warm up"));
    REQUIRE(b.step_until([&] {
        const agents::History* h = b.world->get<agents::History>(agent);
        return h && h->answered == 1;
    }));
    saver->flush();
    const auto state = *b.world->get<agents::History>(agent);
    agents::Message piece;
    piece.from = agent;
    piece.text = b.world->payloads().put("piece", 5, b.world->step_number());
    piece.input = state.input;
    piece.kind = uint8_t(agents::Kind::Answer);
    REQUIRE(b.world->send(agent, piece));
    const auto piece_from = std::chrono::steady_clock::now();
    b.world->step();
    const double piece_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - piece_from).count();
    REQUIRE(has_text(b, agent, "piece"));
    saver->flush();
    b.world->step();
    saver->flush();
    const uint64_t before = b.world->get<agents::History>(agent)->count;
    const auto save_from = std::chrono::steady_clock::now();
    b.world->step();
    saver->flush();
    const double save_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - save_from).count();
    CHECK(b.world->get<agents::History>(agent)->count == before);
    const auto sent = std::chrono::steady_clock::now().time_since_epoch();
    REQUIRE(agents::send(*b.world, agent, b.counted, "next"));
    uint64_t started = 0;
    size_t conversations = 0;
    REQUIRE(b.step_until([&] { return trace(script.trace_file, 2, started, conversations); }));
    const auto sent_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(sent).count();
#if defined(__linux__)
    const uint64_t resident = usage(getpid()).resident;
    REQUIRE(resident > 0);
#else
    const uint64_t resident = 0;
#endif
    std::printf("agent history_10000: entries=%llu piece_step_ms=%.3f next_model_ms=%.3f idle_save_ms=%.3f board_rss_bytes=%llu\n",
                (unsigned long long)before, piece_ms, (double(started) - double(sent_ns)) / 1e6, save_ms, (unsigned long long)resident);
}

TEST_CASE("agent loop: opening a board starts the main agent only once") {
    FakeBoard b;
    REQUIRE(b.attach());
    CHECK(b.world->has_system("system_main_board_agent"));
    for (int i = 0; i != 10; ++i) b.step();
    CHECK(b.world->has_system("system_main_board_agent"));
    int agents = 0;
    b.world->query<const agents::Identity>().each([&](Id, const agents::Identity& identity) {
        if (!identity.ipad) {
            CHECK(std::string(identity.name) == "main_board_agent");
            ++agents;
        }
    });
    CHECK(agents == 1);
}

TEST_CASE("agent loop: messages in one step append to the agent history in order") {
    FakeBoard b;
    REQUIRE(b.attach());
    Id agent;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) agent = id;
    });
    REQUIRE(agent);
    REQUIRE(agents::send(*b.world, agent, b.counted, "first", 4));
    REQUIRE(agents::send(*b.world, agent, b.other, "second", 5));
    b.step();
    const auto history = agents::history(*b.world, agent);
    REQUIRE(history);
    REQUIRE(history->size() == 2);
    CHECK((*history)[0].text == "first");
    CHECK((*history)[0].from == b.counted);
    CHECK((*history)[0].call == 4);
    CHECK((*history)[1].text == "second");
    CHECK((*history)[1].from == b.other);
    CHECK((*history)[1].call == 5);
}

TEST_CASE("agent loop: a model answer reaches the agent history") {
    FakeBoard b;
    REQUIRE(b.attach());
    Id agent;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (!identity.ipad) agent = id; });
    REQUIRE(agent);
    const agents::ModelScript script{{{{0, agents::ModelEventKind::Text, {}, "hello"}}}, false};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "question"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "hello") && has_kind(b, agent, agents::Kind::End); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    REQUIRE(entries->size() == 3);
    CHECK((*entries)[0].text == "question");
    CHECK((*entries)[1].text == "hello");
}

TEST_CASE("agent loop: a failed model start retries without a new message") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.fail_starts = 2;
    script.trace_file = b.dir.path + "/failed-start-trace";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "after retry"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "question"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "after retry"); }));
    CHECK(trace_count(script.trace_file, "start", 1) == 3);
}

TEST_CASE("agent loop: worker keeps a streaming answer before the next message") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.gate_file = b.dir.path + "/worker-stream-gate";
    script.trace_file = b.dir.path + "/worker-stream-trace";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "first piece"}, {0, agents::ModelEventKind::Text, {}, "last piece", 1}},
                    {{0, agents::ModelEventKind::Text, {}, "second answer"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "first"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first piece"); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "second"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "second"); }));
    for (int i = 0; i != 20; ++i) b.step();
    CHECK(trace_count(script.trace_file, "start", 2) == 0);
    std::ofstream(script.gate_file) << 1;
    REQUIRE(b.step_until([&] { return has_text(b, agent, "last piece") && has_text(b, agent, "second answer"); }));
    CHECK(trace_count(script.trace_file, "start", 1) == 1);
    CHECK(trace_count(script.trace_file, "start", 2) == 1);
}

TEST_CASE("agent loop: worker batches both tool results and intervening messages") {
    bool reverse = false;
    SUBCASE("first then second") { reverse = false; }
    SUBCASE("second then first") { reverse = true; }
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.trace_file = b.dir.path + (reverse ? "/worker-tools-reverse" : "/worker-tools-forward");
    script.calls.resize(4);
    script.calls[0] = {{0, agents::ModelEventKind::Tool, {}, "tool one"}, {0, agents::ModelEventKind::Tool, {}, "tool two"}};
    script.calls[3] = {{0, agents::ModelEventKind::Text, {}, "both done"}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "tool one") && has_text(b, agent, "tool two") && has_kind(b, agent, agents::Kind::End); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    std::vector<uint64_t> calls;
    for (const auto& entry : *entries) if (entry.kind == uint8_t(agents::Kind::Tool)) calls.push_back(entry.call);
    REQUIRE(calls.size() == 2);
    REQUIRE(agents::send(*b.world, agent, b.other, "first result", calls[reverse ? 1 : 0], uint8_t(agents::Kind::Result)));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first result"); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "between results"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "between results"); }));
    for (int i = 0; i != 20; ++i) b.step();
    CHECK(trace_count(script.trace_file, "start", 2) == 0);
    CHECK(trace_count(script.trace_file, "start", 3) == 0);
    REQUIRE(agents::send(*b.world, agent, b.other, "second result", calls[reverse ? 0 : 1], uint8_t(agents::Kind::Result)));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "both done"); }));
    CHECK(trace_count(script.trace_file, "start", 4) == 1);
    std::ifstream in(script.trace_file);
    std::string line, history;
    while (std::getline(in, line)) if (line.starts_with("history 4 ")) history += line + '\n';
    const auto first = history.find("first result"), message = history.find("between results"), second = history.find("second result");
    CHECK(first != std::string::npos);
    CHECK(message != std::string::npos);
    CHECK(second != std::string::npos);
    CHECK(first < message);
    CHECK(message < second);
}

TEST_CASE("agent loop: stop interrupts a streaming worker and its tool") {
    const auto stop_kind = []<typename K>() -> std::optional<uint8_t> {
        if constexpr (requires { K::Stop; }) return uint8_t(K::Stop);
        return {};
    };
    const auto stop = stop_kind.template operator()<agents::Kind>();
    REQUIRE(stop);
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.gate_file = b.dir.path + "/worker-stop-gate";
    script.trace_file = b.dir.path + "/worker-stop-trace";
    const std::string request = R"({"name":"long tool","arguments":{"value":"not the name"}})";
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, request}, {0, agents::ModelEventKind::Text, {}, "too late", 1}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, request); }));
    auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    const auto tool = std::find_if(entries->begin(), entries->end(), [&](const auto& line) { return line.text == request; });
    REQUIRE(tool != entries->end());
    const uint64_t call = tool->call;
    REQUIRE(agents::send(*b.world, agent, b.counted, "", 0, *stop));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "Interrupted."); }));
    std::ofstream(script.gate_file) << 1;
    REQUIRE(agents::send(*b.world, agent, b.other, "late outcome", call, uint8_t(agents::Kind::Result)));
    REQUIRE(b.step_until([&] {
        const auto lines = agents::history(*b.world, agent);
        return lines && std::any_of(lines->begin(), lines->end(), [](const auto& line) {
            return line.kind == uint8_t(agents::Kind::Message) && line.text == "long tool: late outcome";
        });
    }));
    for (int i = 0; i != 20; ++i) b.step();
    CHECK_FALSE(has_text(b, agent, "too late"));
    CHECK(trace_count(script.trace_file, "start", 1) == 1);
}

TEST_CASE("agent loop: entries carry their wall clock creation time") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    const auto milliseconds = [] { return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()); };
    const uint64_t before = milliseconds();
    REQUIRE(agents::send(*b.world, agent, b.counted, "timestamped"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "timestamped"); }));
    const uint64_t after = milliseconds();
    const auto time_of = []<typename E>(const E& entry) -> uint64_t {
        if constexpr (requires { entry.made_ms; }) return entry.made_ms;
        return 0;
    };
    const auto* history = b.world->get<agents::History>(agent);
    REQUIRE(history);
    const auto* entry = b.world->get<agents::Entry>(history->last);
    REQUIRE(entry);
    const uint64_t time = time_of(*entry);
    CHECK(time >= before);
    CHECK(time <= after);
}

TEST_CASE("agent loop: a new message starts a second call while the first is pending") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    auto identity = *b.world->get<agents::Identity>(agent);
    identity.replace_on_input = 1;
    b.world->set(agent, identity);
    agents::ModelScript script;
    script.late_after_cancel = true;
    script.gate_file = b.dir.path + "/two-calls-gate";
    script.trace_file = b.dir.path + "/two-calls-trace";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "old answer", 1}},
                    {{0, agents::ModelEventKind::Text, {}, "new answer"}, {0, agents::ModelEventKind::Text, {}, "after gate", 1}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "first"));
    uint64_t started = 0;
    size_t conversations = 0;
    REQUIRE(b.step_until([&] { return trace(script.trace_file, 1, started, conversations); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "second"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "new answer"); }));
    std::ofstream(script.gate_file) << 1;
    REQUIRE(b.step_until([&] { return has_text(b, agent, "after gate"); }));
    CHECK_FALSE(has_text(b, agent, "old answer"));
}

TEST_CASE("agent loop: a newer message fences late text, tools and speech without undoing a handoff") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    auto identity = *b.world->get<agents::Identity>(agent);
    identity.replace_on_input = 1;
    b.world->set(agent, identity);
    const Id worker = b.world->create(b.root, agents::Identity{});
    REQUIRE(agents::send(*b.world, agent, b.counted, "first"));
    b.step();
    const auto event = [&](const char* text, agents::Kind kind, Id target = {}) {
        agents::Message message;
        message.from = agent;
        message.target = target;
        message.text = b.world->payloads().put(text, std::char_traits<char>::length(text), b.world->step_number());
        message.input = 1;
        message.kind = uint8_t(kind);
        return message;
    };
    REQUIRE(b.world->send(agent, event("handed off", agents::Kind::Handoff, worker)));
    b.step();
    REQUIRE(has_text(b, worker, "handed off"));
    REQUIRE(agents::send(*b.world, agent, b.counted, "new"));
    REQUIRE(b.world->send(agent, event("stale text", agents::Kind::Answer)));
    REQUIRE(b.world->send(agent, event("stale tool", agents::Kind::Tool)));
    REQUIRE(b.world->send(agent, event("stale speech", agents::Kind::Speech)));
    b.step();
    CHECK_FALSE(has_text(b, agent, "stale text"));
    CHECK_FALSE(has_text(b, agent, "stale tool"));
    CHECK_FALSE(has_text(b, agent, "stale speech"));
    CHECK(has_text(b, worker, "handed off"));
}

TEST_CASE("agent loop: a cancelled played call can arrive late without committing any piece") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    auto identity = *b.world->get<agents::Identity>(agent);
    identity.replace_on_input = 1;
    b.world->set(agent, identity);
    agents::ModelScript script;
    script.late_after_cancel = true;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "started"},
                     {0, agents::ModelEventKind::Text, {}, "late text", 1},
                     {0, agents::ModelEventKind::Tool, {}, "late tool", 1},
                     {0, agents::ModelEventKind::Speech, {}, "late speech", 1}},
                    {{0, agents::ModelEventKind::Text, {}, "fresh"}, {0, agents::ModelEventKind::Text, {}, "after gate", 1}}};
    script.gate_file = b.dir.path + "/model-gate";
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "old"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "started"); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "new"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "fresh"); }));
    std::ofstream(script.gate_file) << 1;
    REQUIRE(b.step_until([&] { return has_text(b, agent, "after gate"); }));
    CHECK_FALSE(has_text(b, agent, "late text"));
    CHECK_FALSE(has_text(b, agent, "late tool"));
    CHECK_FALSE(has_text(b, agent, "late speech"));
}

TEST_CASE("agent loop: interaction hands work to the main agent and receives its answer") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 25;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad), worker = agent_for(b);
    agents::ModelScript front, back;
    front.calls = {{{0, agents::ModelEventKind::Message, worker, "make sun"}}, {{0, agents::ModelEventKind::Text, {}, "look here"}}};
    back.calls = {{{0, agents::ModelEventKind::Message, interaction, "sun ready"}}};
    play(b, interaction, front);
    play(b, worker, back);
    REQUIRE(agents::send(*b.world, interaction, b.counted, "make a sun"));
    REQUIRE(b.step_until([&] { return has_text(b, interaction, "look here"); }));
    CHECK(has_text(b, worker, "make sun"));
    CHECK(has_text(b, interaction, "sun ready"));
}

TEST_CASE("agent loop: partial words replace one value without making history entries") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 28;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad);
    for (int i = 0; i < 100; ++i) REQUIRE(agents::converse(*b.world, interaction, "word " + std::to_string(i), 0, false, true));
    b.world->step();
    const auto* h = b.world->get<agents::History>(interaction);
    REQUIRE(h);
    CHECK(h->count == 0);
    CHECK(h->input == 100);
    CHECK(h->talking);
    const PayloadBytes* words = b.world->payloads().get(h->words);
    REQUIRE(words);
    CHECK(std::string(reinterpret_cast<const char*>(words->data()), words->size()) == "word 99");
    REQUIRE(agents::converse(*b.world, interaction, "word 99", 0, true, false));
    b.world->step();
    h = b.world->get<agents::History>(interaction);
    REQUIRE(h);
    CHECK(h->input == 100);
    CHECK(h->count == 1);
    CHECK_FALSE(h->talking);
    CHECK_FALSE(bool(h->words));
}

TEST_CASE("agent loop: spoken and heard conversation is shared and partial words invalidate an answer") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 29;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad);
    REQUIRE(agents::converse(*b.world, interaction, "make this", 0, false, true));
    b.step();
    agents::Message stale;
    stale.from = interaction;
    stale.text = b.world->payloads().put("old", 3, b.world->step_number());
    stale.input = 1;
    stale.kind = uint8_t(agents::Kind::Speech);
    REQUIRE(agents::converse(*b.world, interaction, "make this a sun", 0, true, false));
    REQUIRE(b.world->send(interaction, stale));
    b.step();
    CHECK_FALSE(has_text(b, interaction, "old"));
    REQUIRE(agents::converse(*b.world, interaction, "I can do that", 1, true, false));
    b.step();
    const auto shared = agents::conversation(*b.world, interaction);
    REQUIRE(shared);
    REQUIRE(shared->size() == 2);
    CHECK((*shared)[0].text == "make this a sun");
    CHECK((*shared)[1].text == "I can do that");
    CHECK(agent_for(b));
}

TEST_CASE("agent loop: every agent's model snapshot sees both iPads' conversations") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 31;
    const Id first = machines::pair(*b.world, arrived);
    arrived.key[0] = 32;
    const Id second = machines::pair(*b.world, arrived);
    REQUIRE(first);
    REQUIRE(second);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, first)) && bool(agent_for(b, second)); }));
    const Id interaction = agent_for(b, first), other = agent_for(b, second), main = agent_for(b);
    REQUIRE(agents::converse(*b.world, interaction, "first person", 0, true, false));
    REQUIRE(agents::converse(*b.world, other, "second person", 0, true, false));
    b.step();
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "seen"}}};
    const std::string interaction_trace = b.dir.path + "/interaction-trace", main_trace = b.dir.path + "/main-trace";
    script.trace_file = interaction_trace;
    play(b, interaction, script);
    script.trace_file = main_trace;
    play(b, main, script);
    REQUIRE(agents::send(*b.world, interaction, b.counted, "look"));
    REQUIRE(agents::send(*b.world, main, b.counted, "look"));
    uint64_t a = 0, m = 0;
    size_t a_conversations = 0, m_conversations = 0;
    REQUIRE(b.step_until([&] { return trace(interaction_trace, 2, a, a_conversations) && trace(main_trace, 1, m, m_conversations); }));
    CHECK(a_conversations == 2);
    CHECK(m_conversations == 2);
}

TEST_CASE("agent loop: a ready early answer is delivered next step when final words match") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 33;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad);
    agents::ModelScript script;
    script.trace_file = b.dir.path + "/same-words-trace";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "early answer"}}};
    play(b, interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, "make a sun", 0, false, true));
    REQUIRE(b.step_until([&] { return trace_count(script.trace_file, "piece", 1, 0) == 1; }));
    CHECK_FALSE(has_text(b, interaction, "early answer"));
    REQUIRE(agents::converse(*b.world, interaction, "make a sun", 0, false, true));
    b.world->step();
    const auto before = *b.world->get<agents::History>(interaction);
    CHECK(before.count == 0);
    CHECK(before.input == 1);
    const std::string name = "system_ipad_" + std::to_string(ipad.device()) + "_interaction_agent";
    const uint64_t pushed = last_push(*b.world, name);
    REQUIRE(agents::converse(*b.world, interaction, "make a sun", 0, true, false));
    b.world->step();
    REQUIRE(b.world->get<agents::History>(interaction));
    CHECK(b.world->get<agents::History>(interaction)->input == 1);
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    while (last_push(*b.world, name) == pushed && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(last_push(*b.world, name) != pushed);
    b.world->step();
    CHECK(has_text(b, interaction, "early answer"));
    CHECK(trace_count(script.trace_file, "start", 1) == 1);
}

TEST_CASE("agent loop: early tool calls wait for final words even during a pause") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 35;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad);
    agents::ModelScript script;
    script.trace_file = b.dir.path + "/early-tool-trace";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "early words"}, {0, agents::ModelEventKind::Tool, {}, "early tool"}}};
    play(b, interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, "build it", 0, false, true));
    REQUIRE(b.step_until([&] { return trace_count(script.trace_file, "piece", 1, 1) == 1; }));
    REQUIRE(agents::converse(*b.world, interaction, "build it", 0, false, false));
    REQUIRE(b.step_until([&] { return has_text(b, interaction, "early words"); }));
    CHECK_FALSE(has_text(b, interaction, "early tool"));
    REQUIRE(agents::converse(*b.world, interaction, "build it", 0, true, false));
    CHECK(b.step_until([&] { return has_text(b, interaction, "early tool"); }));
    CHECK(trace_count(script.trace_file, "start", 1) == 1);
}

TEST_CASE("agent loop: final punctuation and case do not restart a spoken answer") {
    std::string partial, final;
    SUBCASE("capital and period") { partial = "make it bigger"; final = "Make it bigger."; }
    SUBCASE("doubled spaces and punctuation") { partial = "make  it bigger"; final = "Make it, bigger!"; }
    SUBCASE("decimal is preserved") { partial = "make it 1.5"; final = "Make it 1.5."; }
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 38;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad);
    agents::ModelScript script;
    script.trace_file = b.dir.path + "/same-words-trace";
    script.calls = {{{0, agents::ModelEventKind::Speech, {}, "spoken once"}}, {{0, agents::ModelEventKind::Speech, {}, "spoken twice"}}};
    play(b, interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, partial, 0, false, true));
    REQUIRE(b.step_until([&] { return trace_count(script.trace_file, "piece", 1, 0) == 1; }));
    REQUIRE(agents::converse(*b.world, interaction, partial, 0, false, false));
    REQUIRE(b.step_until([&] { return has_text(b, interaction, "spoken once"); }));
    REQUIRE(agents::converse(*b.world, interaction, final, 0, true, false));
    for (int i = 0; i < 20; ++i) { b.world->step(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    CHECK(trace_count(script.trace_file, "start", 1) == 1);
    CHECK(trace_count(script.trace_file, "start", 2) == 0);
    CHECK_FALSE(has_text(b, interaction, "spoken twice"));
}

TEST_CASE("agent loop: changed final words discard the early answer and ask again") {
    std::string partial, final;
    SUBCASE("extra words") { partial = "make it bigger"; final = "Make it bigger, and red."; }
    SUBCASE("internal punctuation") { partial = "make it 1.5"; final = "Make it 15."; }
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 34;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad);
    agents::ModelScript script;
    script.trace_file = b.dir.path + "/changed-words-trace";
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "obsolete"}}, {{0, agents::ModelEventKind::Text, {}, "corrected"}}};
    play(b, interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, partial, 0, false, true));
    REQUIRE(b.step_until([&] { return trace_count(script.trace_file, "piece", 1, 0) == 1; }));
    CHECK_FALSE(has_text(b, interaction, "obsolete"));
    REQUIRE(agents::converse(*b.world, interaction, final, 0, true, false));
    REQUIRE(b.step_until([&] { return has_text(b, interaction, "corrected"); }));
    CHECK_FALSE(has_text(b, interaction, "obsolete"));
    CHECK(trace_count(script.trace_file, "start", 1) == 1);
    CHECK(trace_count(script.trace_file, "start", 2) == 1);
}

TEST_CASE("agent loop: worker messages wait while the person is talking") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 37;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad), worker = agent_for(b);
    agents::ModelScript script;
    script.calls = {{}, {{0, agents::ModelEventKind::Text, {}, "worker answer"}}};
    script.trace_file = b.dir.path + "/talking-trace";
    play(b, interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, "hold on", 0, false, true));
    uint64_t started = 0;
    size_t conversations = 0;
    REQUIRE(b.step_until([&] { return trace(script.trace_file, 1, started, conversations); }));
    REQUIRE(agents::send(*b.world, interaction, worker, "finished"));
    b.step();
    CHECK_FALSE(has_text(b, interaction, "worker answer"));
    REQUIRE(agents::converse(*b.world, interaction, "hold on", 0, true, false));
    CHECK(b.step_until([&] { return has_text(b, interaction, "worker answer"); }));
}

TEST_CASE("agent loop: reopening the agent process keeps one main agent") {
    FakeBoard b;
    REQUIRE(b.attach());
    Id before;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) before = id;
    });
    REQUIRE(before);
    b.code_process_controller.reset();
    b.open();
    REQUIRE(b.attach());
    CHECK(b.world->has_system("system_main_board_agent"));
    int found = 0;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) {
            CHECK(id == before);
            ++found;
        }
    });
    CHECK(found == 1);
}

TEST_CASE("agent loop: an agent can replace and remove the asynchronous library agent") {
    FakeBoard b;
    REQUIRE(b.attach());
    const std::string code = std::string(kHeaders) + "dv::code_process::replace_system(\"system_main_board_agent\", [](dv::World& w) { "
        "if (!dv::pull(w)) return; w.set(" + id_of(b.counted) + ", dv::StepRate{9}); dv::push(w); while (dv::wait(w)) {} });";
    REQUIRE(b.compile(code, 7).ok);
    REQUIRE(b.step_until([&] { return b.count() == 9; }));
    b.world->stop_system("system_main_board_agent");
    CHECK_FALSE(b.world->has_system("system_main_board_agent"));
    CHECK(b.world->in_library("system_main_board_agent"));
    CHECK(b.world->system("system_main_board_agent"));
}

TEST_CASE("agent loop: stopping the library agent remains stopped on reopen") {
    FakeBoard b;
    REQUIRE(b.attach());
    b.world->stop_system("system_main_board_agent");
    b.code_process_controller.reset();
    b.open();
    REQUIRE(b.attach());
    bool running = false;
    for (const auto& system : b.world->systems()) running |= system.name == "system_main_board_agent";
    CHECK_FALSE(running);
    CHECK(b.world->in_library("system_main_board_agent"));
}

TEST_CASE("agent loop: a saved board continues its conversation after a restart") {
    FakeBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "first answer"}}, {{0, agents::ModelEventKind::Text, {}, "second answer"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "first question"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first answer") && has_kind(b, agent, agents::Kind::End); }));
    b.step();
    restart_from_disk(b, saver, disk.path, [] {}, fake_settings());
    REQUIRE(b.attach());
    CHECK(agent_for(b) == agent);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first answer"); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "second question"));
    CHECK(b.step_until([&] { return has_text(b, agent, "second answer"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "first answer"; }) == 1);
}

TEST_CASE("agent loop: an interrupted answer starts again from the whole saved history") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.gate_file = b.dir.path + "/unfinished-gate";
    script.trace_file = b.dir.path + "/unfinished-trace";
    script.resume_after = "part one";
    script.resume_call = 1;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "part one"}, {0, agents::ModelEventKind::Text, {}, "old continuation", 1}},
                    {{0, agents::ModelEventKind::Text, {}, "new answer"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "question"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "part one"); }));
    const pid_t process = b.code_process_controller->host().agent_process().pid();
    REQUIRE(process > 0);
    REQUIRE(kill(process, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "new answer"); }));
    CHECK(has_text(b, agent, "part one"));
    CHECK_FALSE(has_text(b, agent, "old continuation"));
    CHECK(trace_count(script.trace_file, "start", 1) == 2);
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    const auto close = std::find_if(entries->begin(), entries->end(), [](const auto& line) {
        return line.kind == uint8_t(agents::Kind::Error) && line.text == "Interrupted by a restart.";
    });
    REQUIRE(close != entries->end());
    CHECK(close < std::find_if(entries->begin(), entries->end(), [](const auto& line) { return line.text == "new answer"; }));
    std::ifstream in(script.trace_file);
    const std::string trace_text((std::istreambuf_iterator<char>(in)), {});
    const auto start = trace_text.rfind("start ");
    REQUIRE(start != std::string::npos);
    CHECK(trace_text.find(" 9 0 Interrupted by a restart.\n", start) != std::string::npos);
}

TEST_CASE("agent loop: recovery closes a cut answer before continuing") {
    bool tool = false;
    SUBCASE("cut text") {}
    SUBCASE("cut between tools") { tool = true; }
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.gate_file = b.dir.path + "/restart-close-gate";
    script.trace_file = b.dir.path + "/restart-close-trace";
    script.resume_after = tool ? "first tool" : "cut answer";
    script.resume_call = 1;
    script.calls = {{{0, tool ? agents::ModelEventKind::Tool : agents::ModelEventKind::Text, {}, script.resume_after},
                     {0, tool ? agents::ModelEventKind::Tool : agents::ModelEventKind::Text, {}, "old continuation", 1}},
                    {{0, agents::ModelEventKind::Text, {}, "second answer", 2}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "first question"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, script.resume_after); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "before restart"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "before restart"); }));
    const pid_t process = b.code_process_controller->host().agent_process().pid();
    REQUIRE(process > 0);
    REQUIRE(kill(process, SIGKILL) == 0);
    REQUIRE(b.step_until([&] {
        const auto entries = agents::history(*b.world, agent);
        return entries && std::any_of(entries->begin(), entries->end(), [](const auto& line) {
            return line.kind == uint8_t(agents::Kind::Error) && line.text == "Interrupted by a restart.";
        });
    }));
    REQUIRE(b.step_until([&] {
        std::ifstream in(script.trace_file);
        const std::string text((std::istreambuf_iterator<char>(in)), {});
        const auto start = text.rfind("start ");
        return start != std::string::npos && text.find(" 9 0 Interrupted by a restart.\n", start) != std::string::npos;
    }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "after restart"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "after restart"); }));
    std::ofstream(script.gate_file) << 2;
    REQUIRE(b.step_until([&] { return has_text(b, agent, "second answer"); }));
    CHECK_FALSE(has_text(b, agent, "old continuation"));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    auto position = [&](std::string_view text, agents::Kind kind) {
        return std::find_if(entries->begin(), entries->end(), [&](const auto& line) { return line.kind == uint8_t(kind) && line.text == text; });
    };
    const auto before = position("before restart", agents::Kind::Message);
    const auto close = position("Interrupted by a restart.", agents::Kind::Error);
    const auto after = position("after restart", agents::Kind::Message);
    const auto answer = position("second answer", agents::Kind::Answer);
    REQUIRE(before != entries->end());
    REQUIRE(close != entries->end());
    REQUIRE(after != entries->end());
    REQUIRE(answer != entries->end());
    CHECK(before < close);
    CHECK(close < after);
    CHECK(after < answer);
    if (tool) {
        const auto result = position("Interrupted by a restart.", agents::Kind::Result);
        REQUIRE(result != entries->end());
        CHECK(before < result);
        CHECK(result < close);
    }
}

TEST_CASE("agent loop: a tool interrupted by a process crash is unknown and not repeated") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "external action"}}, {{0, agents::ModelEventKind::Text, {}, "understood"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "external action"); }));
    const pid_t first = b.code_process_controller->host().agent_process().pid();
    REQUIRE(first > 0);
    REQUIRE(kill(first, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "Interrupted by a restart."); }));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "understood"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "external action"; }) == 1);
}

TEST_CASE("agent loop: a saved board reports an unfinished tool as unknown after restart") {
    FakeBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "once only"}}, {{0, agents::ModelEventKind::Text, {}, "saw unknown"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "once only"); }));
    b.step();
    restart_from_disk(b, saver, disk.path, [] {}, fake_settings());
    REQUIRE(b.attach());
    REQUIRE(b.step_until([&] { return has_text(b, agent, "Interrupted by a restart."); }));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "saw unknown"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "once only"; }) == 1);
}

TEST_CASE("agent loop: multiple tools in one call have distinct unknown outcomes") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "tool one"}, {0, agents::ModelEventKind::Tool, {}, "tool two"}},
                    {}, {{0, agents::ModelEventKind::Text, {}, "both unknown"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "tool one") && has_text(b, agent, "tool two"); }));
    const pid_t process = b.code_process_controller->host().agent_process().pid();
    REQUIRE(process > 0);
    REQUIRE(kill(process, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "both unknown"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.kind == uint8_t(agents::Kind::Result) && entry.text == "Interrupted by a restart."; }) == 2);
}

TEST_CASE("agent loop: multiple tool results start one new call on their shared history") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.trace_file = b.dir.path + "/tool-results-trace";
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "tool one"}, {0, agents::ModelEventKind::Tool, {}, "tool two"}},
                    {}, {{0, agents::ModelEventKind::Text, {}, "both finished"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "tool one") && has_text(b, agent, "tool two"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    std::vector<uint64_t> calls;
    for (const auto& entry : *entries) if (entry.kind == uint8_t(agents::Kind::Tool)) calls.push_back(entry.call);
    REQUIRE(calls.size() == 2);
    CHECK(calls[0] != calls[1]);
    REQUIRE(agents::send(*b.world, agent, b.other, "result one", calls[0], uint8_t(agents::Kind::Result)));
    REQUIRE(agents::send(*b.world, agent, b.other, "result two", calls[1], uint8_t(agents::Kind::Result)));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "both finished"); }));
    CHECK(trace_count(script.trace_file, "start", 3) == 1);
}

TEST_CASE("agent loop: a completed tool is not reported unknown") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "finished tool"}, {0, agents::ModelEventKind::Tool, {}, "unfinished tool"}}, {}, {}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "finished tool") && has_text(b, agent, "unfinished tool"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    const auto finished = std::find_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "finished tool"; });
    REQUIRE(finished != entries->end());
    REQUIRE(agents::send(*b.world, agent, b.other, "result", finished->call, uint8_t(agents::Kind::Result)));
    b.step();
    const pid_t process = b.code_process_controller->host().agent_process().pid();
    REQUIRE(process > 0);
    REQUIRE(kill(process, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "Interrupted by a restart."); }));
    const auto after = agents::history(*b.world, agent);
    REQUIRE(after);
    CHECK(std::count_if(after->begin(), after->end(), [](const auto& entry) { return entry.kind == uint8_t(agents::Kind::Result) && entry.text == "Interrupted by a restart."; }) == 1);
}

TEST_CASE("agent loop: changing the model keeps outstanding tool calls distinct") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript first, second;
    first.calls = {{{0, agents::ModelEventKind::Tool, {}, "first tool"}}};
    second.calls = {{}, {}, {{0, agents::ModelEventKind::Tool, {}, "second tool"}}, {{0, agents::ModelEventKind::Text, {}, "after both"}}};
    play(b, agent, first);
    REQUIRE(agents::send(*b.world, agent, b.counted, "one"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first tool"); }));
    const auto before = agents::history(*b.world, agent);
    REQUIRE(before);
    const auto first_tool = std::find_if(before->begin(), before->end(), [](const auto& entry) { return entry.text == "first tool"; });
    REQUIRE(first_tool != before->end());
    const uint64_t first_call = first_tool->call;
    play(b, agent, second);
    REQUIRE(agents::send(*b.world, agent, b.counted, "two"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "two"); }));
    for (int i = 0; i != 20; ++i) b.step();
    CHECK_FALSE(has_text(b, agent, "second tool"));
    REQUIRE(agents::send(*b.world, agent, b.other, "first result", first_call, uint8_t(agents::Kind::Result)));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "second tool"); }));
    const pid_t process = b.code_process_controller->host().agent_process().pid();
    REQUIRE(process > 0);
    REQUIRE(kill(process, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "after both"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.kind == uint8_t(agents::Kind::Result) && entry.text == "Interrupted by a restart."; }) == 1);
}

TEST_CASE("agent loop: the agents' process starts again without making a new agent") {
    FakeBoard b;
    REQUIRE(b.attach());
    const pid_t first = b.code_process_controller->host().agent_process().pid();
    REQUIRE(first > 0);
    Id entity;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (!identity.ipad) entity = id;
    });
    REQUIRE(entity);
    REQUIRE(kill(first, SIGKILL) == 0);
    CHECK(b.step_until([&] {
        const pid_t now = b.code_process_controller->host().agent_process().pid();
        return now > 0 && now != first;
    }));
    CHECK(b.world->alive(entity));
    CHECK(b.world->has_system("system_main_board_agent"));
}

TEST_CASE("agent loop: an iPad gets its agent when its board arrives later") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id ipad = b.world->create({}, IPad{});
    b.step();
    const std::string name = "system_ipad_" + std::to_string(ipad.device()) + "_interaction_agent";
    CHECK_FALSE(b.world->has_system(name));
    b.world->create(ipad, machines::Board{});
    CHECK(b.step_until([&] { return b.world->has_system(name); }));
}

TEST_CASE("agent loop: a board gets its interaction agent when its iPad arrives later") {
    FakeBoard b;
    REQUIRE(b.attach());
    const Id ipad = b.world->create();
    b.world->create(ipad, machines::Board{});
    b.step();
    const std::string name = "system_ipad_" + std::to_string(ipad.device()) + "_interaction_agent";
    CHECK_FALSE(b.world->has_system(name));
    b.world->set(ipad, IPad{});
    CHECK(b.step_until([&] { return b.world->has_system(name); }));
}

TEST_CASE("agent loop: an iPad on the board has its own waiting interaction agent") {
    FakeBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 17;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(machines::board_of(*b.world, ipad));
    const std::string name = "system_ipad_" + std::to_string(ipad.device()) + "_interaction_agent";
    CHECK(b.step_until([&] { return b.world->has_system(name); }));
    CHECK(b.world->has_system("system_main_board_agent"));
    int agents = 0;
    b.world->query<const agents::Identity>().each([&](Id, const agents::Identity& identity) {
        if (identity.ipad == ipad) {
            CHECK(std::string(identity.name) == "ipad_" + std::to_string(ipad.device()) + "_interaction_agent");
            ++agents;
        }
    });
    CHECK(agents == 1);
}
