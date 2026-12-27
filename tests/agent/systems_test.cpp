#include <doctest/doctest.h>
#include <signal.h>
#include <sys/wait.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <stdexcept>

#include "agent/behaviors.hpp"
#include "agent_board.hpp"
#include "davinci/save.hpp"

using namespace dv;
using namespace dv::code_process;

using namespace agent_board;

namespace {

// A call at a snippet's top level.
std::string top_level(const std::string& call) { return "dv::code_process::" + call + ";\n"; }

// ... with a name and code, whose body runs with `r` writing the entity's StepRate, and what follows the code.
std::string call_with(const std::string& call, const std::string& name, Id e, const std::string& body, const std::string& after = "") {
    return top_level(call + "(\"" + name + "\", [](dv::World& w) { auto r = w.write<dv::StepRate>(" + id_of(e) + "); " + body + " }" + after + ")");
}

// A whole snippet of one such call; a snippet's includes come before any of its code.
std::string call_snippet(const std::string& call, const std::string& name, Id e, const std::string& body, const std::string& after = "") {
    return kHeaders + call_with(call, name, e, body, after);
}

CompileResult compile_as(AgentBoard& b, uint16_t agent, const std::string& source) {
    const uint64_t id = b.code_process_controller->host().compile(source, agent);
    const auto answer = [&] { return std::find_if(b.compiled.begin(), b.compiled.end(), [&](const CompileResult& r) { return r.id == id; }); };
    REQUIRE(b.step_until([&] { return answer() != b.compiled.end(); }));
    REQUIRE_MESSAGE(answer()->ok, answer()->diagnostics);
    return *answer();
}

Id counter(AgentBoard& b) {
    const Id e = b.world->create(b.root);
    b.world->set(e, StepRate{0});
    return e;
}

void steps(AgentBoard& b, int n) {
    for (int i = 0; i < n; ++i) b.step();
}

// The code process ends as if something outside had killed it, and a new one loads the session.
void reload(AgentBoard& b) {
    const size_t starts = b.code_process_controller->host().starts();
    kill(b.code_process_controller->host().pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.code_process_controller->host().starts() > starts; }));
    REQUIRE(b.attach());
}

// The board's agent code closes and opens again from what the board saved, as when the main node restarts.
void reopen(AgentBoard& b) {
    b.code_process_controller.reset();
    b.compiled.clear();
    b.open();
    REQUIRE(b.attach());
}

// The main node stops, and starts again from the disk; what it adds of its own is there before its agents' code opens.
void restart_from_disk(AgentBoard& b, std::unique_ptr<save::Saver>& saver, const std::string& dir, const std::function<void()>& add_own = [] {}) {
    b.code_process_controller.reset();
    saver.reset();
    b.library.reset();
    b.world.reset();
    b.shared.reset();
    b.compiled.clear();
    b.shared = SharedWorld::create(0, test_place(), nullptr);
    REQUIRE(b.shared);
    save::Loaded loaded = save::load(dir, [&] { return b.shared->make_world(); });
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    CHECK(loaded.warning == "");
    b.world = std::move(loaded.world);
    b.world->payloads().backing = save::payload_reader(dir);
    b.library = std::make_unique<board::Library>(*b.world);
    b.root = b.library->open();
    saver = std::make_unique<save::Saver>(*b.world, dir, 1);
    add_own();
    b.open();
}

// Ends the code process as something outside would, and returns once it's dead, however long that takes.
void kill_between_steps(const Host& host) {
    kill(host.pid(), SIGKILL);
    siginfo_t ended;
    REQUIRE(waitid(P_PID, id_t(host.pid()), &ended, WEXITED | WNOWAIT) == 0);
}

// Waits while the board stands still.
void attach_without_a_step(Host& host) {
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (!host.attached() && std::chrono::steady_clock::now() < until) {
        host.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(host.attached());
}

World::SystemInfo info_of(World& w, const std::string& name) {
    for (const World::SystemInfo& s : w.systems())
        if (s.name == name) return s;
    const std::string missing = "no system named " + name;
    FAIL(missing);
    return {};
}

} // namespace

TEST_CASE("agent system: staged while its snippet compiles, kept only if the snippet compiled") {
    Behaviors& s = Behaviors::get();
    int runs = 0;
    Registered kept;
    {
        Behaviors::Scope compiling("snippet that fails");
        s.add_system("ghost", [&](World&) { ++runs; });
        s.drop();
    }
    {
        Behaviors::Scope compiling("snippet that compiles");
        s.add_system("kept", [&](World&) { ++runs; });
        kept = s.commit();
    }
    auto w = World::create(0, kTestReserve);
    CHECK_FALSE(s.run_system(behavior_of("snippet that fails", "ghost"), *w));
    REQUIRE(kept.systems.size() == 1);
    CHECK(kept.systems[0] == SystemEntry{"kept", behavior_of("snippet that compiles", "kept")});
    CHECK(s.run_system(kept.systems[0].behavior, *w));
    CHECK(runs == 1);
    CHECK_THROWS_AS(s.add_system("outside a snippet", [](World&) {}), std::logic_error);

    // A behavior is its name in its snippet's text: never 0, never a once-action's mark, never an observer's.
    CHECK(behavior_of("a", "x") == behavior_of("a", "x"));
    CHECK(behavior_of("a", "x") != behavior_of("b", "x"));
    CHECK(behavior_of("a", "x") != behavior_of("a", "y"));
    CHECK(behavior_of("a", "x") != observer_behavior_of("a", "x"));
    CHECK(behavior_of("a", "x") != 0);
    CHECK((behavior_of("a", "x") & kOnceAction) == 0);
}

TEST_CASE("agent system: runs every board step as one turn, at its place among the board's systems") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile(system_snippet("grow", b.counted, "r->hz += 1;"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(r.registered.systems.size() == 1);
    CHECK(r.registered.systems[0].name == "grow");
    CHECK(b.code_process_controller->systems().behavior("grow") == r.registered.systems[0].behavior);
    CHECK(b.world->has_system("grow"));

    std::vector<float> after, later;
    b.world->system_after("grow", "test.after", [&](World&) { after.push_back(b.count()); });
    // One of the board's own added later still runs before the agent's.
    b.world->system("test.later", [&](World&) { later.push_back(b.count()); });
    b.before.clear();
    for (int i = 0; i < 5; ++i) b.step();
    REQUIRE(b.before.size() == 5);
    REQUIRE(after.size() == 5);
    for (size_t i = 0; i < 5; ++i) CHECK(after[i] == b.before[i] + 1);
    CHECK(later == b.before);
}

TEST_CASE("agent system: replace_system's code for the same name takes over at the next step, in the same place") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult one = b.compile(system_snippet("grow", b.counted, "r->hz += 1;"));
    REQUIRE_MESSAGE(one.ok, one.diagnostics);
    std::vector<float> after;
    b.world->system_after("grow", "test.after", [&](World&) { after.push_back(b.count()); });
    CompileResult ten = b.compile(call_snippet("replace_system", "grow", b.counted, "r->hz += 10;"));
    REQUIRE_MESSAGE(ten.ok, ten.diagnostics);
    REQUIRE(ten.registered.systems.size() == 1);
    CHECK(ten.registered.systems[0].behavior != one.registered.systems[0].behavior);
    CHECK(b.code_process_controller->systems().behavior("grow") == ten.registered.systems[0].behavior);

    b.before.clear();
    after.clear();
    for (int i = 0; i < 3; ++i) b.step();
    REQUIRE(after.size() == 3);
    for (size_t i = 0; i < 3; ++i) CHECK(after[i] == b.before[i] + 10);
}

TEST_CASE("agent system: one that crashes the code process is disabled; the others come back with the fresh process") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("steady", b.counted, "r->hz += 1;")).ok);
    CompileResult boom = b.compile("#include <cstdlib>\n" + system_snippet("boom", b.other, "r->hz += 1; if (r->hz >= 3) std::abort();"));
    REQUIRE_MESSAGE(boom.ok, boom.diagnostics);
    uint64_t crashed = boom.registered.systems.at(0).behavior;

    REQUIRE(b.step_until([&] { return b.code_process_controller->host().disabled(crashed); }));
    CHECK(b.code_process_controller->host().session().disabled == std::vector<uint64_t>{crashed});
    CHECK(b.notices("behavior " + std::to_string(crashed) + " is disabled") == 1);
    CHECK(b.count(b.other) == 3);

    REQUIRE(b.attach());
    float steady = b.count();
    for (int i = 0; i < 5; ++i) b.step();
    CHECK(b.count() == steady + 5);
    CHECK(b.count(b.other) == 3);
    CHECK(b.code_process_controller->host().starts() == 2);
}

TEST_CASE("agent system: a snippet that fails after registering one leaves no system behind, here or in the fresh process") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string failing = std::string(kHeaders) + "static int dv_registers = (dv::code_process::system(\"ghost\", [](dv::World& w) { w.write<dv::StepRate>(" +
                          id_of(b.counted) + ")->hz += 100; }), 0);\nextern \"C\" int dv_no_such_symbol();\ndv_no_such_symbol();\n";
    CompileResult r = b.compile(failing);
    CHECK_FALSE(r.ok);
    CHECK(r.registered.systems.empty());
    CHECK_FALSE(b.world->has_system("ghost"));
    REQUIRE(b.attach());
    float was = b.count();
    for (int i = 0; i < 5; ++i) b.step();
    CHECK(b.count() == was);
    CHECK_FALSE(b.world->has_system("ghost"));
}

TEST_CASE("agent system: the board's saved session puts its systems back in the order when the node opens the board again") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("grow", b.counted, "r->hz += 1;")).ok);
    b.code_process_controller.reset();
    CHECK_FALSE(b.world->has_system("grow"));
    float was = b.count();
    b.world->step();
    CHECK(b.count() == was);

    b.open();
    REQUIRE(b.attach());
    CHECK(b.world->has_system("grow"));
    was = b.count();
    for (int i = 0; i < 3; ++i) b.step();
    CHECK(b.count() == was + 3);
}

TEST_CASE("agent system: a name a board system already has is refused with a notice, and the board's own goes on") {
    AgentBoard b;
    int board_runs = 0;
    b.world->system("taken", [&](World&) { ++board_runs; });
    REQUIRE(b.attach());
    CompileResult r = b.compile(system_snippet("taken", b.counted, "r->hz += 1;"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    CHECK(b.notices("a system named taken already runs on the board") == 1);
    CHECK(b.code_process_controller->systems().behavior("taken") == 0);
    float was = b.count();
    int runs = board_runs;
    for (int i = 0; i < 3; ++i) b.step();
    CHECK(b.count() == was);
    CHECK(board_runs == runs + 3);
}

TEST_CASE("agent system: one that throws every step is reported to the Clang CLI once, and keeps its place") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile("#include <stdexcept>\n" + system_snippet("thrower", b.counted, "r->hz += 1; throw std::runtime_error(\"nope\");"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    float was = b.count();
    for (int i = 0; i < 10; ++i) b.step();
    CHECK(b.count() == was + 10);
    CHECK(b.notices("system thrower: it threw: nope") == 1);
    CHECK(b.code_process_controller->host().session().disabled.empty());
}

TEST_CASE("agent system: every step, once, every N seconds and once after N seconds run exactly as often, at 60 and at 120 steps a second") {
    AgentBoard b;
    REQUIRE(b.attach());
    for (const int hz : {60, 120}) {
        CAPTURE(hz);
        b.world->set(b.root, StepRate{float(hz)});
        const std::string at = std::to_string(hz);
        const Id always = counter(b), first = counter(b), halves = counter(b), later = counter(b);
        b.step();
        const std::string body = "r->hz += 1;";
        compile_as(b, 0, call_snippet("system", "always " + at, always, body) + call_with("system", "first " + at, first, body, ", dv::once()") +
                             call_with("system", "halves " + at, halves, body, ", dv::every(0.5)") +
                             call_with("system", "later " + at, later, body, ", dv::once_after(1)"));
        CHECK(b.count(always) == 1);
        CHECK(b.count(first) == 1);
        CHECK_FALSE(b.world->has_system("first " + at));
        steps(b, hz - 1);
        CHECK(b.count(later) == 0);
        CHECK(b.world->has_system("later " + at));
        b.step();
        CHECK(b.count(later) == 1);
        CHECK_FALSE(b.world->has_system("later " + at));
        steps(b, hz);
        CHECK(b.count(always) == 2 * hz + 1);
        CHECK(b.count(first) == 1);
        CHECK(b.count(halves) == 4);
        CHECK(b.count(later) == 1);
    }
}

TEST_CASE("agent system: set_how_often changes how often one runs, by name and from another snippet") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 0, call_snippet("system", "clock", b.counted, "r->hz += 1;", ", dv::every(100)"));
    steps(b, 10);
    CHECK(b.count() == 0);
    compile_as(b, 0, kHeaders + top_level("set_how_often(\"clock\", dv::every(0.5))"));
    CHECK(b.world->how_often("clock") == every(0.5));
    steps(b, 60);
    CHECK(b.count() == 2);
    compile_as(b, 0, kHeaders + top_level("set_how_often(\"no such clock\", dv::every(1))"));
    CHECK(b.notices("no system named no such clock") == 1);
}

TEST_CASE("agent system: one that ran once doesn't run again after a crash or a restart of the board; one still to run does, once") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id later = counter(b);
    compile_as(b, 0, call_snippet("system", "first", b.counted, "r->hz += 1;", ", dv::once()") +
                         top_level("once([](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.other) + ")->hz += 1; })") +
                         call_with("system", "later", later, "r->hz += 1;", ", dv::once_after(3600)"));
    const auto ran = [&] { return std::vector<float>{b.count(), b.count(b.other), b.count(later)}; };
    CHECK(ran() == std::vector<float>{1, 1, 0});
    reload(b);
    steps(b, 5);
    CHECK(ran() == std::vector<float>{1, 1, 0});
    reopen(b);
    steps(b, 5);
    CHECK(ran() == std::vector<float>{1, 1, 0});
    CHECK(b.world->how_often("later") == once_after(3600));
    compile_as(b, 0, kHeaders + top_level("set_how_often(\"later\", dv::once_after(0.1))"));
    REQUIRE(b.step_until([&] { return b.count(later) > 0; }));
    CHECK_FALSE(b.world->has_system("later"));
    reopen(b);
    steps(b, 200);
    CHECK(ran() == std::vector<float>{1, 1, 1});
}

TEST_CASE("agent system: a run-once snippet runs again when it is sent again") {
    AgentBoard b;
    REQUIRE(b.attach());
    const std::string source = call_snippet("system", "first", b.counted, "r->hz += 1;", ", dv::once()");
    for (int i = 1; i <= 3; ++i) {
        compile_as(b, 0, source);
        CHECK(b.count() == i);
    }
}

TEST_CASE("agent system: a taken name is refused, for the agent that has it and for another; both are told who has it, and it goes on") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, system_snippet("grow", b.counted, "r->hz += 1;"));
    compile_as(b, 7, system_snippet("grow", b.counted, "r->hz += 10;"));
    compile_as(b, 8, system_snippet("grow", b.counted, "r->hz += 100;"));
    std::vector<std::string> told;
    for (const std::string& n : b.code_process_controller->host().look().notices)
        if (n.find("a system named grow already runs on the board") != std::string::npos) told.push_back(n);
    REQUIRE(told.size() == 2);
    CHECK(told[0].find("for agent 7: ") == 0);
    CHECK(told[0].find("it is yours") != std::string::npos);
    CHECK(told[1].find("for agent 8: ") == 0);
    CHECK(told[1].find("it is agent 7's") != std::string::npos);

    const auto grows_by_one = [&] {
        const float was = b.count();
        steps(b, 5);
        CHECK(b.count() == was + 5);
        CHECK(b.notices("a system named grow") == 0);
    };
    grows_by_one();
    reload(b);
    grows_by_one();
    reopen(b);
    grows_by_one();
}

TEST_CASE("agent system: replaced code keeps how often the system runs and whether it is on") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 0, call_snippet("system", "clock", b.counted, "r->hz += 1;", ", dv::every(0.5)"));
    steps(b, 30);
    CHECK(b.count() == 1);
    compile_as(b, 0, call_snippet("replace_system", "clock", b.counted, "r->hz += 100;"));
    CHECK(b.world->how_often("clock") == every(0.5));
    const float was = b.count();
    steps(b, 60);
    CHECK(b.count() == was + 200);
    b.world->enable_system("clock", false);
    compile_as(b, 0, call_snippet("replace_system", "clock", b.counted, "r->hz += 1000;"));
    steps(b, 60);
    CHECK(b.count() == was + 200);
    reopen(b);
    steps(b, 60);
    CHECK(b.count() == was + 200);
    CHECK_FALSE(info_of(*b.world, "clock").on);
    compile_as(b, 0, call_snippet("replace_system", "no such clock", b.counted, "r->hz += 1;"));
    CHECK(b.notices("no system named no such clock") == 1);
}

TEST_CASE("agent system: a crash or a turn over its deadline switches off the code, not the system: corrected code of the same name runs at once") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string wrong;
    SUBCASE("a crash") { wrong = "r->hz += 1; std::abort();"; }
    SUBCASE("a turn over its deadline") { wrong = "r->hz += 1; for (volatile unsigned i = 0;;) i = i + 1;"; }
    compile_as(b, 0, "#include <cstdlib>\n" + call_snippet("system", "boom", b.counted, wrong));
    REQUIRE(b.step_until([&] { return !b.code_process_controller->host().session().disabled.empty(); }));
    REQUIRE(b.attach());
    steps(b, 5);
    CHECK(b.count() == 1);
    CHECK(b.world->has_system("boom"));
    CHECK(info_of(*b.world, "boom").crashed);
    CHECK(info_of(*b.world, "boom").on);
    CHECK(b.notices("system boom: its code") == 1);

    compile_as(b, 0, call_snippet("replace_system", "boom", b.counted, "r->hz += 10;"));
    CHECK_FALSE(info_of(*b.world, "boom").crashed);
    const float was = b.count();
    CHECK(was > 1);
    steps(b, 5);
    CHECK(b.count() == was + 50);
    reopen(b);
    const float then = b.count();
    steps(b, 5);
    CHECK(b.count() == then + 50);
}

TEST_CASE("agent system: agents' code replaces one of DaVinci's own in its place; while that code can't run nothing runs there, and the board's step goes on") {
    AgentBoard b;
    std::vector<std::string> order;
    World& w = *b.world;
    w.system("after ours", [&](World&) { order.push_back("after " + std::to_string(int(b.count()))); });
    const auto add_ours = [&] { w.system_before("after ours", "ours", [&](World&) { order.push_back("ours"); }); };
    add_ours();
    REQUIRE(b.attach());
    compile_as(b, 7, call_snippet("replace_system", "ours", b.counted, "r->hz += 1;"));
    using Order = std::vector<std::string>;
    const auto one_step = [&] {
        order.clear();
        b.step();
        return order;
    };
    const auto after = [&](int more) { return Order{"after " + std::to_string(int(b.count()) + more)}; };
    const auto runs = [&] {
        const Order agents = after(1);
        CHECK(one_step() == agents);
    };
    const auto nothing_runs = [&] {
        const Order rest = after(0);
        CHECK(one_step() == rest);
    };
    runs();
    CHECK(info_of(w, "ours").author.agent == 7);

    // While the code process is away, and while the agent is off.
    kill_between_steps(b.code_process_controller->host());
    nothing_runs();
    REQUIRE(b.attach());
    runs();
    w.enable_author(7, false);
    nothing_runs();
    w.enable_author(7, true);
    runs();

    // The main node starts again and adds its own first.
    b.code_process_controller.reset();
    CHECK_FALSE(w.has_system("ours"));
    add_ours();
    b.compiled.clear();
    b.open();
    order.clear();
    REQUIRE(b.attach());
    CHECK(std::count(order.begin(), order.end(), "ours") == 0);
    runs();

    compile_as(b, 7, "#include <cstdlib>\n" + call_snippet("replace_system", "ours", b.counted, "std::abort();"));
    REQUIRE(b.step_until([&] { return info_of(w, "ours").crashed; }));
    nothing_runs();
    CHECK(b.notices("for agent 7: system ours: its code crashed") == 1);
    REQUIRE(b.attach());
    nothing_runs();
}

TEST_CASE("agent system: agents' code can't replace or slow down a system that has to see every step or one that runs agents' code, and is told why; DaVinci's own C++ can") {
    AgentBoard b;
    World& w = *b.world;
    ScratchDir disk;
    const save::Saver saver(w, disk.path, 1);
    REQUIRE(b.attach());
    const auto refused = [&](const std::string& name, const std::string& why) {
        CAPTURE(name);
        compile_as(b, 7, call_snippet("replace_system", name, b.counted, "r->hz += 1;") + top_level("set_how_often(\"" + name + "\", dv::every(100))"));
        steps(b, 3);
        CHECK(b.count() == 0);
        CHECK(w.has_system(name));
        CHECK(info_of(w, name).author == Author{});
        CHECK(w.how_often(name) == HowOften{});
        CHECK(b.notices("for agent 7: agents' code can't change system " + name + ": " + why) == 2);
    };
    for (const char* name : {"dv.payloads", "dv.text.changed", "dv.derive", "dv.save"}) refused(name, "it has to see every step");
    for (const char* name : {"dv.code_process", "dv.code_process.observers"}) refused(name, "it runs agents' code");
    w.set_how_often("dv.derive", every(100));
    CHECK(w.how_often("dv.derive") == every(100));
}

TEST_CASE("agent system: any other of DaVinci's own can still be replaced and slowed down by agents' code") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, call_snippet("replace_system", "dv.lifetime", b.counted, "r->hz += 1;") + top_level("set_how_often(\"dv.lifetime\", dv::every(0.5))"));
    CHECK(info_of(*b.world, "dv.lifetime").author.agent == 7);
    steps(b, 60);
    CHECK(b.count() == 2);
    CHECK(b.notices("dv.lifetime") == 0);
}

namespace systems_test {
struct Knock {
    int32_t n = 0;
};
} // namespace systems_test
DV_FIELDS(systems_test::Knock, n)

namespace {

// Agent code that hears each Knock by adding to the entity's StepRate.
std::string hears(const std::string& name, Id e) {
    return "namespace systems_test { struct Knock { int n; }; }\n"
           "dv::code_process::on<systems_test::Knock>(\"" + name + "\", [](dv::World& w, dv::Id, const systems_test::Knock&) { auto r = w.write<dv::StepRate>(" +
           id_of(e) + "); r->hz += 1; });\n";
}

} // namespace

TEST_CASE("agent system: everything one agent wrote goes off and on together, observers too, and stays off over a restart of the board") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id heard7 = counter(b), heard8 = counter(b), eight = counter(b), waits = counter(b);
    compile_as(b, 7, system_snippet("7", b.counted, "r->hz += 1;") + hears("7 hears", heard7));
    compile_as(b, 8, system_snippet("8", eight, "r->hz += 1;") + hears("8 hears", heard8));
    const std::vector<Id> all{b.counted, heard7, eight, heard8};
    // How much each counter grew in one step with one knock.
    const auto grew = [&] {
        std::vector<float> before, by;
        for (Id e : all) before.push_back(b.count(e));
        b.world->emit(b.counted, systems_test::Knock{1});
        b.step();
        for (size_t i = 0; i < all.size(); ++i) by.push_back(b.count(all[i]) - before[i]);
        return by;
    };
    CHECK(grew() == std::vector<float>{1, 1, 1, 1});
    compile_as(b, 0, kHeaders + top_level("enable_author(7, false)"));
    CHECK(grew() == std::vector<float>{0, 0, 1, 1});
    b.code_process_controller.reset();
    b.world->enable_author(7, true);
    b.compiled.clear();
    b.open();
    REQUIRE(b.attach());
    CHECK(grew() == std::vector<float>{0, 0, 1, 1});
    CHECK_FALSE(info_of(*b.world, "7").author_on);
    // Run-once code it sends meanwhile is answered at once, and runs when its agent is on again.
    const std::string once = kHeaders + top_level("once([](dv::World& w) { w.write<dv::StepRate>(" + id_of(waits) + ")->hz += 1; })");
    CHECK(compile_as(b, 7, once).output.find("switched off") != std::string::npos);
    CHECK(b.count(waits) == 0);
    compile_as(b, 0, kHeaders + top_level("enable_author(7, true)"));
    CHECK(b.count(waits) == 1);
    CHECK(grew() == std::vector<float>{1, 1, 1, 1});
    compile_as(b, 0, kHeaders + top_level("enable_author(0, false)"));
    CHECK(b.notices("can't be switched off") == 1);
}

TEST_CASE("agent system: every change keeps the agent that wrote its code, run-once code and observers too, also after a restart of the board") {
    AgentBoard b;
    World& w = *b.world;
    const Id once7 = counter(b), heard7 = counter(b), heard8 = counter(b);
    std::map<uint64_t, uint16_t> by;
    w.system(World::Phase::Publish, "test.authors", [&](World& wd) {
        for (const Change& c : wd.step_changes())
            if (c.type == wd.type<StepRate>()) by[c.id.v] = c.author.agent;
    });
    REQUIRE(b.attach());
    compile_as(b, 7, system_snippet("7", b.counted, "r->hz += 1;") + hears("7 hears", heard7) +
                         top_level("once([](dv::World& w) { w.write<dv::StepRate>(" + id_of(once7) + ")->hz += 1; })"));
    compile_as(b, 8, system_snippet("8", b.other, "r->hz += 1;") + hears("8 hears", heard8));
    CHECK(by[once7.v] == 7);
    const std::map<uint64_t, uint16_t> expected{{b.counted.v, 7}, {heard7.v, 7}, {b.other.v, 8}, {heard8.v, 8}};
    const auto authors_of_a_step = [&] {
        by.clear();
        w.emit(b.counted, systems_test::Knock{1});
        b.step();
        return by;
    };
    CHECK(authors_of_a_step() == expected);
    reload(b);
    CHECK(authors_of_a_step() == expected);
    reopen(b);
    CHECK(authors_of_a_step() == expected);
    CHECK(info_of(w, "7").author.agent == 7);
    CHECK(info_of(w, "8").author.agent == 8);
}

namespace {

// Takes no step until the snippet's answer is on its way: the next one compiles after it, and leaves a file.
void compile_between_steps(AgentBoard& b, uint16_t agent, const std::string& source) {
    const std::string answered = b.dir.path + "/answered";
    Host& host = b.code_process_controller->host();
    host.compile(source, agent);
    host.compile("#include <fstream>\nstd::ofstream(\"" + answered + "\") << 1;\n", agent);
    const auto until = std::chrono::steady_clock::now() + kPatience;
    while (!std::filesystem::exists(answered) && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(std::filesystem::exists(answered));
}

} // namespace

TEST_CASE("agent system: a system and an observer sent while the code process loads the session run, also when their answer comes in the step it attaches in") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id heard = counter(b);
    compile_as(b, 7, system_snippet("saved", b.other, "r->hz += 1;"));
    Host* host = &b.code_process_controller->host();
    SUBCASE("the board opens") {
        b.code_process_controller.reset();
        b.open();
        host = &b.code_process_controller->host();
    }
    SUBCASE("a successor takes over while it loads, because the retired code process died") {
        const pid_t retired = host->pid();
        const size_t starts = host->starts();
        host->retire();
        REQUIRE(b.step_until([&] { return host->starts() > starts; }));
        REQUIRE(host->pid() == retired);
        kill_between_steps(*host);
        b.step();
    }
    REQUIRE(host->state() == CodeProcessState::Starting);
    compile_between_steps(b, 7, system_snippet("new", b.counted, "r->hz += 1;") + hears("new hears", heard));
    b.step();
    REQUIRE(host->attached());

    const float was = b.count(), was_saved = b.count(b.other), was_heard = b.count(heard);
    for (int i = 0; i < 3; ++i) {
        b.world->emit(b.counted, systems_test::Knock{1});
        b.step();
    }
    CHECK(b.count() == was + 3);
    CHECK(b.count(heard) == was_heard + 3);
    CHECK(b.count(b.other) == was_saved + 3);
    CHECK_FALSE(info_of(*b.world, "new").crashed);
    CHECK(b.notices("no longer loads") == 0);
}

TEST_CASE("agent system: a turn longer than a whole step gives one notice naming the system over 100 steps, and one more once its code is replaced") {
    AgentBoard b;
    REQUIRE(b.attach());
    const std::string slow = "r->hz += 1; usleep(20000);";
    compile_as(b, 7, "#include <unistd.h>\n" + system_snippet("slow", b.counted, slow));
    steps(b, 100);
    CHECK(b.count() == 101);
    CHECK(b.notices("for agent 7: system slow took") == 1);
    compile_as(b, 7, "#include <unistd.h>\n" + call_snippet("replace_system", "slow", b.counted, slow + slow));
    steps(b, 5);
    CHECK(b.notices("for agent 7: system slow took") == 1);
    CHECK(b.code_process_controller->host().session().disabled.empty());
}

TEST_CASE("agent system: agent code lists the systems of all four phases, as they were when the step began") {
    AgentBoard b;
    REQUIRE(b.attach());
    b.world->enable_system("test.before", false);
    compile_as(b, 7, call_snippet("system", "clock", b.other, "r->hz += 0;", ", dv::every(9)"));
    const std::string look = R"cpp(
        bool phases[4] = {};
        int right = 0;
        for (const dv::World::SystemInfo& s : w.systems()) {
            phases[int(s.phase)] = true;
            if (s.name == "clock") right += s.how_often == dv::every(9) && s.on && s.author_on && s.author.agent == 7 && !s.crashed;
            if (s.name == "test.before") right += !s.on && s.author.agent == 0;
            if (s.name == "looks") right += s.phase == dv::World::Phase::Systems;
        }
        r->hz = float(right) + 10 * (phases[0] && phases[1] && phases[2] && phases[3]);
    )cpp";
    compile_as(b, 0, call_snippet("system", "looks", b.counted, look));
    b.step();
    CHECK(b.count() == 13);
    b.world->remove_system("test.before");
    steps(b, 2);
    CHECK(b.count() == 12);
}

TEST_CASE("agent system: once() is a system that runs once: it prints into its snippet's answer, has the agent as its author and never runs again on a reload") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::vector<World::SystemInfo> seen;
    b.world->system("test.looks", [&](World& w) {
        for (const World::SystemInfo& s : w.systems())
            if (s.how_often.once) seen.push_back(s);
    });
    const std::string source = std::string(kHeaders) + "dv::code_process::print(\"compiled\\n\");\n" +
                               "dv::code_process::once([](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.counted) +
                               ")->hz += 42; dv::code_process::print(\"set\\n\"); });\n" +
                               "dv::code_process::once([](dv::World&) { dv::code_process::print(\"and again\\n\"); });\n";
    CHECK(compile_as(b, 7, source).output == "compiled\nset\nand again\n");
    CHECK(b.count() == 42);
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].name == "once");
    CHECK(seen[1].name == "once 2");
    CHECK(seen[0].author.agent == 7);
    CHECK_FALSE(b.world->has_system("once"));
    CHECK_FALSE(b.world->has_system("once 2"));

    reload(b);
    steps(b, 10);
    CHECK(b.count() == 42);
}

TEST_CASE("agent system: run-once code that crashes the process fails its snippet's answer, disables nothing and never runs again") {
    std::vector<Crash> crashes;
    AgentBoard b;
    REQUIRE(b.attach());
    b.code_process_controller->host().on_crash = [&](const Crash& c) { crashes.push_back(c); };
    CompileResult r = b.compile("#include <cstdlib>\n" + std::string(kHeaders) + "dv::code_process::once([](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.counted) +
                                ")->hz += 1; std::abort(); });\n");
    CHECK_FALSE(r.ok);
    CHECK(r.diagnostics.find("run-once code did not finish") != std::string::npos);
    REQUIRE(crashes.size() == 1);
    CHECK((crashes[0].running & kOnceAction));
    CHECK(b.code_process_controller->host().session().disabled.empty());
    REQUIRE(b.attach());
    steps(b, 10);
    CHECK(b.count() == 1);
}

TEST_CASE("agent system: run-once code that throws says so in its snippet's answer") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile("#include <stdexcept>\n" + std::string(kHeaders) +
                                "dv::code_process::once([](dv::World&) { dv::code_process::print(\"so far\\n\"); throw std::runtime_error(\"nope\"); });\n");
    CHECK(r.ok);
    CHECK(r.output == "so far\nit threw: nope\n");
}

TEST_CASE("agent system: one of DaVinci's own whose replacement ran once doesn't come back by itself, also after a restart, and its name is free; unreplaced, it can't be told to run once") {
    AgentBoard b;
    World& w = *b.world;
    int ours = 0;
    const auto add_ours = [&] { w.system("ours", [&](World&) { ++ours; }); };
    add_ours();
    REQUIRE(b.attach());
    compile_as(b, 7, kHeaders + top_level("set_how_often(\"ours\", dv::once_after(0.1))"));
    CHECK(b.notices("for agent 7: system ours is DaVinci's own") == 1);
    steps(b, 10);
    REQUIRE(w.has_system("ours"));
    CHECK(w.how_often("ours") == HowOften{});

    compile_as(b, 7, call_snippet("replace_system", "ours", b.counted, "r->hz += 1;") + top_level("set_how_often(\"ours\", dv::once())"));
    const int ran = ours;
    const auto gone = [&] {
        steps(b, 5);
        CHECK(b.count() == 1);
        CHECK(ours == ran);
        CHECK_FALSE(w.has_system("ours"));
    };
    gone();
    // DaVinci adds every system of its own when the main node starts.
    const auto restart = [&] {
        b.code_process_controller.reset();
        w.remove_system("ours");
        add_ours();
        b.compiled.clear();
        b.open();
        REQUIRE(b.attach());
    };
    restart();
    gone();

    compile_as(b, 8, system_snippet("ours", b.counted, "r->hz += 1;"));
    restart();
    const float was = b.count();
    steps(b, 5);
    CHECK(b.count() == was + 5);
    CHECK(ours == ran);
    CHECK(b.notices("is not back") == 0);
}

TEST_CASE("agent system: one of DaVinci's own that is added after the board's agent code opens comes back replaced") {
    AgentBoard b;
    World& w = *b.world;
    int ours = 0;
    const auto add_ours = [&] { w.system("late", [&](World&) { ++ours; }); };
    add_ours();
    REQUIRE(b.attach());
    compile_as(b, 7, call_snippet("replace_system", "late", b.counted, "r->hz += 1;"));
    const int ran = ours;
    b.code_process_controller.reset();
    w.remove_system("late");

    b.open();
    add_ours();
    REQUIRE(b.attach());
    const float was = b.count();
    steps(b, 5);
    CHECK(b.count() == was + 5);
    CHECK(ours == ran);
    CHECK(b.notices("is not back") == 0);
}

TEST_CASE("agent system: an agent's own gives way when the board opens again and DaVinci has one of its name by then, and its author is told") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    compile_as(b, 7, system_snippet("late", b.counted, "r->hz += 1;"));
    b.code_process_controller.reset();

    b.open();
    REQUIRE_FALSE(w.has_system("late"));
    int ours = 0;
    w.system("late", [&](World&) { ++ours; });
    REQUIRE(b.attach());
    const int ran = ours;
    const float was = b.count();
    steps(b, 5);
    CHECK(ours == ran + 5);
    CHECK(b.count() == was);
    CHECK(b.notices("for agent 7: system late is not back") == 1);
}

TEST_CASE("agent system: a list of systems too long to show is told once, to the agent whose code came last; once it fits, agents' code sees it again") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    compile_as(b, 7, call_snippet("system", "looks", b.counted, "r->hz = float(w.systems().size());"));
    b.step();
    const float shown = b.count();
    const std::string endless(test_settings().turn_bytes, 'x');
    w.system(endless, [](World&) {});
    steps(b, 2);
    w.enable_system("test.before", false);
    steps(b, 2);
    CHECK(b.count() == shown);
    CHECK(b.notices("for agent 7: the list of systems") == 1);

    w.remove_system(endless);
    w.system("one more", [](World&) {});
    steps(b, 2);
    CHECK(b.count() == shown + 1);
    CHECK(b.notices("the list of systems") == 0);
}

TEST_CASE("agent system: a board whose agent code asked for dv.save once a second loads as it was when it stopped") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    compile_as(b, 0, kHeaders + top_level("set_how_often(\"dv.save\", dv::every(1))"));
    CHECK(b.notices("agents' code can't change system dv.save") == 1);
    for (int i = 1; i <= 180; ++i) {
        b.world->set(b.counted, StepRate{float(i)});
        b.step();
    }
    saver.reset();
    const save::Loaded loaded = save::load(disk.path);
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    CHECK(loaded.warning == "");
    CHECK(loaded.world->get<StepRate>(b.counted)->hz == 180);
}

TEST_CASE("agent system: a board loaded from disk runs the systems it ran, with their places, settings and authors, and none that ran once") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    const World::SystemFn own = [](World&) {};
    b.world->system("ours", own);
    REQUIRE(b.attach());
    const Id clock = counter(b), later = counter(b), first = counter(b);
    const std::string body = "r->hz += 1;";
    compile_as(b, 7, call_snippet("system", "clock", clock, body, ", dv::every(0.5)") + call_with("system", "later", later, body, ", dv::once_after(3600)") +
                         call_with("system", "first", first, body, ", dv::once()"));
    compile_as(b, 8, call_snippet("replace_system", "ours", b.counted, body));
    steps(b, 2);
    const auto running = [&] {
        std::vector<World::SystemInfo> out;
        for (const World::SystemInfo& s : b.world->systems())
            if (s.name == "clock" || s.name == "later" || s.name == "first" || s.name == "ours") out.push_back(s);
        return out;
    };
    const std::vector<World::SystemInfo> ran = running();
    CHECK(ran.size() == 3);

    restart_from_disk(b, saver, disk.path, [&] { b.world->system("ours", own); });
    REQUIRE(b.attach());

    CHECK((running() == ran));
    const float clocked = b.count(clock), counted = b.count();
    steps(b, 60);
    CHECK(b.count() == counted + 60);
    CHECK(b.count(clock) == clocked + 2);
    CHECK(b.count(later) == 0);
    CHECK(b.count(first) == 1);
}

TEST_CASE("agent system: counting goes on over a restart, so a system runs at the step it would have run at without it, and one that runs once does so once") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    bool main_node = false;
    SUBCASE("of the main node") { main_node = true; }
    SUBCASE("of the code process only") {}
    REQUIRE(b.attach());
    const Id clock = counter(b), later = counter(b);
    const std::string body = "r->hz = float(w.step_number());";
    compile_as(b, 7, call_snippet("system", "clock", clock, body, ", dv::every(1)") + call_with("system", "later", later, body, ", dv::once_after(2.5)"));
    const uint64_t added = b.world->step_number() - 1;

    std::map<std::string, std::vector<uint64_t>> ran;
    const auto run_to = [&](uint64_t step) {
        while (b.world->step_number() <= added + step) {
            b.step();
            for (const auto& [name, e] : {std::pair{"clock", clock}, std::pair{"later", later}})
                if (const uint64_t at = uint64_t(b.count(e)); at && (ran[name].empty() || ran[name].back() != at - added)) ran[name].push_back(at - added);
        }
    };
    for (const uint64_t restarted : {30, 100}) {
        run_to(restarted);
        if (main_node) restart_from_disk(b, saver, disk.path);
        else kill_between_steps(b.code_process_controller->host());
        b.step();
        REQUIRE_FALSE(b.code_process_controller->host().attached());
        attach_without_a_step(b.code_process_controller->host());
    }
    run_to(250);
    CHECK(ran["clock"] == std::vector<uint64_t>{60, 120, 180, 240});
    CHECK(ran["later"] == std::vector<uint64_t>{150});
    CHECK_FALSE(b.world->has_system("later"));
}
