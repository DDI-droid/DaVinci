#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <doctest/doctest.h>
#include <signal.h>
#include <unistd.h>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "agent/model.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/payloads.hpp"

using namespace agent_board;

namespace {

Id agent_for(AgentBoard& b, Id ipad = {}) {
    Id found;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (identity.ipad == ipad) found = id; });
    return found;
}

void play(AgentBoard& b, Id agent, const agents::ModelScript& script, uint32_t parallel = 1) {
    const auto bytes = agents::encode_script(script);
    const Hash128 hash = b.world->payloads().put(bytes.data(), bytes.size(), b.world->step_number());
    b.world->set(agent, agents::ModelConfig{hash, parallel});
}

bool has_text(AgentBoard& b, Id agent, const std::string& text) {
    const auto entries = agents::history(*b.world, agent);
    return entries && std::any_of(entries->begin(), entries->end(), [&](const auto& entry) { return entry.text == text; });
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

TEST_CASE("agent loop: played model keeps snapshots and returns late pieces after cancellation") {
    agents::ModelScript script;
    script.late_after_cancel = true;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "one"}}, {{0, agents::ModelEventKind::Speech, {}, "two"}}};
    const auto bytes = agents::encode_script(script);
    agents::ModelScript read;
    REQUIRE(agents::decode_script(bytes, read));
    auto model = agents::played_model(std::move(read));
    agents::ModelRequest request;
    request.messages = 1;
    request.words = 0;
    const uint64_t first = model->start(request);
    request.slot = 1;
    const uint64_t second = model->start(request);
    model->cancel(first);
    const auto events = model->poll();
    REQUIRE(events.size() == 4);
    CHECK(events[0].call == first);
    CHECK(events[0].request.messages == 1);
    CHECK(events[0].request.words == 0);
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
    AgentBoard b;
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
    play(b, main, script);
    const auto sent = std::chrono::steady_clock::now().time_since_epoch();
    REQUIRE(agents::send(*b.world, main, interaction, "start"));
    REQUIRE(b.step_until([&] { return b.world->get<agents::ModelStarted>(main) != nullptr; }));
    const uint64_t started = b.world->get<agents::ModelStarted>(main)->at_ns;
    const auto sent_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(sent).count();
    std::printf("agent send_to_model_start_ms=%.3f\n", (double(started) - double(sent_ns)) / 1e6);
}

TEST_CASE("agent loop: opening a board starts the main agent only once") {
    AgentBoard b;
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
    AgentBoard b;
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
    AgentBoard b;
    REQUIRE(b.attach());
    Id agent;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) { if (!identity.ipad) agent = id; });
    REQUIRE(agent);
    const agents::ModelScript script{{{{0, agents::ModelEventKind::Text, {}, "hello"}}}, false};
    const auto bytes = agents::encode_script(script);
    const Hash128 hash = b.world->payloads().put(bytes.data(), bytes.size(), b.world->step_number());
    b.world->set(agent, agents::ModelConfig{hash, 1});
    REQUIRE(agents::send(*b.world, agent, b.counted, "question"));
    REQUIRE(b.step_until([&] {
        const auto entries = agents::history(*b.world, agent);
        return entries && entries->size() == 2;
    }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK((*entries)[0].text == "question");
    CHECK((*entries)[1].text == "hello");
}

TEST_CASE("agent loop: parallel calls answer from one history") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "first call"}}, {{0, agents::ModelEventKind::Text, {}, "second call"}}};
    play(b, agent, script, 2);
    REQUIRE(agents::send(*b.world, agent, b.counted, "both"));
    CHECK(b.step_until([&] { return has_text(b, agent, "first call") && has_text(b, agent, "second call"); }));
}

TEST_CASE("agent loop: a newer message fences late text, tools and speech without undoing a handoff") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    const Id worker = b.world->create(b.root, agents::Identity{});
    const Hash128 script{5, 7};
    b.world->set(agent, agents::ModelConfig{script, 0});
    REQUIRE(agents::send(*b.world, agent, b.counted, "first"));
    b.step();
    const auto event = [&](const char* text, agents::ModelEventKind kind, Id target = {}) {
        const Hash128 bytes = b.world->payloads().put(text, std::char_traits<char>::length(text), b.world->step_number());
        return agents::ModelOutput{target, bytes, script, 1, 0, 0, 0, uint32_t(kind), uint8_t(kind)};
    };
    REQUIRE(b.world->send(agent, event("handed off", agents::ModelEventKind::Message, worker)));
    b.step();
    REQUIRE(has_text(b, worker, "handed off"));
    REQUIRE(b.world->send(agent, event("stale text", agents::ModelEventKind::Text)));
    REQUIRE(b.world->send(agent, event("stale tool", agents::ModelEventKind::Tool)));
    REQUIRE(b.world->send(agent, event("stale speech", agents::ModelEventKind::Speech)));
    REQUIRE(agents::send(*b.world, agent, b.counted, "new"));
    b.step();
    CHECK_FALSE(has_text(b, agent, "stale text"));
    CHECK_FALSE(has_text(b, agent, "stale tool"));
    CHECK_FALSE(has_text(b, agent, "stale speech"));
    CHECK_FALSE(b.world->has<agents::Receipts>(agent));
    CHECK(has_text(b, worker, "handed off"));
}

TEST_CASE("agent loop: a cancelled played call can arrive late without committing any piece") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.late_after_cancel = true;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "started"},
                     {0, agents::ModelEventKind::Text, {}, "late text", 1},
                     {0, agents::ModelEventKind::Tool, {}, "late tool", 1},
                     {0, agents::ModelEventKind::Speech, {}, "late speech", 1}},
                    {{0, agents::ModelEventKind::Text, {}, "fresh"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "old"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "started"); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "new"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "fresh"); }));
    b.world->set(agent, agents::ModelGate{1});
    REQUIRE(b.step_until([&] {
        const auto* made = b.world->get<agents::ModelProduced>(agent);
        return made && made->messages == 1 && made->index == 4;
    }));
    CHECK_FALSE(has_text(b, agent, "late text"));
    CHECK_FALSE(has_text(b, agent, "late tool"));
    CHECK_FALSE(has_text(b, agent, "late speech"));
    CHECK_FALSE(b.world->has<agents::PendingTool>(agent));
}

TEST_CASE("agent loop: interaction hands work to the main agent and receives its answer") {
    AgentBoard b;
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

TEST_CASE("agent loop: spoken and heard conversation is shared and partial words invalidate an answer") {
    AgentBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 29;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad);
    const Hash128 script{11, 12};
    b.world->set(interaction, agents::ModelConfig{script, 0});
    REQUIRE(agents::converse(*b.world, interaction, "make this", 0, false, true));
    b.step();
    const Hash128 stale = b.world->payloads().put("old", 3, b.world->step_number());
    REQUIRE(b.world->send(interaction, agents::ModelOutput{{}, stale, script, 0, 1, 0, 0, 0, uint8_t(agents::ModelEventKind::Speech)}));
    REQUIRE(agents::converse(*b.world, interaction, "make this a sun", 0, true, false));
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
    AgentBoard b;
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
    play(b, interaction, script);
    play(b, main, script);
    REQUIRE(agents::send(*b.world, interaction, b.counted, "look"));
    REQUIRE(agents::send(*b.world, main, b.counted, "look"));
    REQUIRE(b.step_until([&] {
        const auto* a = b.world->get<agents::ModelStarted>(interaction);
        const auto* m = b.world->get<agents::ModelStarted>(main);
        return a && m && a->messages == 1 && m->messages == 1;
    }));
    CHECK(b.world->get<agents::ModelStarted>(interaction)->conversations == 2);
    CHECK(b.world->get<agents::ModelStarted>(main)->conversations == 2);
}

TEST_CASE("agent loop: worker messages wait while the person is talking") {
    AgentBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 37;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(agent_for(b, ipad)); }));
    const Id interaction = agent_for(b, ipad), worker = agent_for(b);
    agents::ModelScript script;
    script.calls = {{}, {}, {{0, agents::ModelEventKind::Text, {}, "worker answer"}}};
    play(b, interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, "hold on", 0, false, true));
    REQUIRE(b.step_until([&] { return b.world->get<agents::ModelStarted>(interaction) != nullptr; }));
    REQUIRE(agents::send(*b.world, interaction, worker, "finished"));
    b.step();
    CHECK_FALSE(has_text(b, interaction, "worker answer"));
    const auto* started = b.world->get<agents::ModelStarted>(interaction);
    REQUIRE(started);
    CHECK(started->messages == 0);
    REQUIRE(agents::converse(*b.world, interaction, "hold on", 0, true, false));
    CHECK(b.step_until([&] { return has_text(b, interaction, "worker answer"); }));
}

TEST_CASE("agent loop: reopening the agent process keeps one main agent") {
    AgentBoard b;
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
    AgentBoard b;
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
    AgentBoard b;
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
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {}, "first answer"}}, {{0, agents::ModelEventKind::Text, {}, "second answer"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "first question"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first answer") && b.world->has<agents::Completed>(agent); }));
    b.step();
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());
    CHECK(agent_for(b) == agent);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first answer"); }));
    REQUIRE(agents::send(*b.world, agent, b.counted, "second question"));
    CHECK(b.step_until([&] { return has_text(b, agent, "second answer"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "first answer"; }) == 1);
}

TEST_CASE("agent loop: a tool interrupted by a process crash is unknown and not repeated") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "external action"}}, {{0, agents::ModelEventKind::Text, {}, "understood"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return b.world->has<agents::PendingTool>(agent); }));
    const pid_t first = b.code_process_controller->host().agent_process().pid();
    REQUIRE(first > 0);
    REQUIRE(kill(first, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "previous tool outcome unknown"); }));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "understood"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "external action"; }) == 1);
    CHECK_FALSE(b.world->has<agents::PendingTool>(agent));
}

TEST_CASE("agent loop: a saved board reports an unfinished tool as unknown after restart") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "once only"}}, {{0, agents::ModelEventKind::Text, {}, "saw unknown"}}};
    play(b, agent, script);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return b.world->has<agents::PendingTool>(agent) && has_text(b, agent, "once only"); }));
    b.step();
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());
    REQUIRE(b.step_until([&] { return has_text(b, agent, "previous tool outcome unknown"); }));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "saw unknown"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "once only"; }) == 1);
}

TEST_CASE("agent loop: a crash reports every outstanding parallel tool as unknown") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "tool one"}}, {{0, agents::ModelEventKind::Tool, {}, "tool two"}},
                    {{0, agents::ModelEventKind::Text, {}, "ack one"}}, {{0, agents::ModelEventKind::Text, {}, "ack two"}}};
    play(b, agent, script, 2);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "tool one") && has_text(b, agent, "tool two"); }));
    const pid_t first = b.code_process_controller->host().agent_process().pid();
    REQUIRE(first > 0);
    REQUIRE(kill(first, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "ack one") && has_text(b, agent, "ack two"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "previous tool outcome unknown"; }) == 2);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "tool one" || entry.text == "tool two"; }) == 2);
}

TEST_CASE("agent loop: a completed parallel tool is not reported unknown") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Tool, {}, "finished tool"}}, {{0, agents::ModelEventKind::Tool, {}, "unfinished tool"}}};
    play(b, agent, script, 2);
    REQUIRE(agents::send(*b.world, agent, b.counted, "start"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "finished tool") && has_text(b, agent, "unfinished tool"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    const auto finished = std::find_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "finished tool"; });
    REQUIRE(finished != entries->end());
    const auto config = *b.world->get<agents::ModelConfig>(agent);
    b.world->set(agent, agents::ModelConfig{config.script, 0});
    REQUIRE(agents::send(*b.world, agent, b.other, "result", finished->call, 255));
    b.step();
    const pid_t process = b.code_process_controller->host().agent_process().pid();
    REQUIRE(process > 0);
    REQUIRE(kill(process, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "previous tool outcome unknown"); }));
    const auto after = agents::history(*b.world, agent);
    REQUIRE(after);
    CHECK(std::count_if(after->begin(), after->end(), [](const auto& entry) { return entry.text == "previous tool outcome unknown"; }) == 1);
}

TEST_CASE("agent loop: changing the model keeps outstanding tool calls distinct") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id agent = agent_for(b);
    REQUIRE(agent);
    agents::ModelScript first, second;
    first.calls = {{{0, agents::ModelEventKind::Tool, {}, "first tool"}}};
    second.calls = {{}, {{0, agents::ModelEventKind::Tool, {}, "second tool"}}, {}, {{0, agents::ModelEventKind::Text, {}, "after both"}}};
    play(b, agent, first);
    REQUIRE(agents::send(*b.world, agent, b.counted, "one"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "first tool"); }));
    play(b, agent, second);
    REQUIRE(agents::send(*b.world, agent, b.counted, "two"));
    REQUIRE(b.step_until([&] { return has_text(b, agent, "second tool"); }));
    const pid_t process = b.code_process_controller->host().agent_process().pid();
    REQUIRE(process > 0);
    REQUIRE(kill(process, SIGKILL) == 0);
    REQUIRE(b.step_until([&] { return has_text(b, agent, "after both"); }));
    const auto entries = agents::history(*b.world, agent);
    REQUIRE(entries);
    CHECK(std::count_if(entries->begin(), entries->end(), [](const auto& entry) { return entry.text == "previous tool outcome unknown"; }) == 2);
}

TEST_CASE("agent loop: the agents' process starts again without making a new agent") {
    AgentBoard b;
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
    AgentBoard b;
    REQUIRE(b.attach());
    const Id ipad = b.world->create({}, IPad{});
    b.step();
    const std::string name = "system_ipad_" + std::to_string(ipad.device()) + "_interaction_agent";
    CHECK_FALSE(b.world->has_system(name));
    b.world->create(ipad, machines::Board{});
    CHECK(b.step_until([&] { return b.world->has_system(name); }));
}

TEST_CASE("agent loop: a board gets its interaction agent when its iPad arrives later") {
    AgentBoard b;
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
    AgentBoard b;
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
