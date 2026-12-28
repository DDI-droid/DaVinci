// Asynchronous systems that agents write: from their C++ to a process of their own, and what they hand in about systems.
#include <doctest/doctest.h>
#include <signal.h>

#include <chrono>
#include <fstream>
#include <string>
#include <thread>

#include "agent_code.hpp"

using namespace agent_board;

namespace async_code {
struct Height {
    float y = 0;
};
// So many of these are more than a push has room for at once.
struct Filler {
    float values[250] = {};
};
struct Knock {
    int32_t n = 0;
};
} // namespace async_code
DV_FIELDS(async_code::Height, y)
DV_FIELDS(async_code::Filler, values)
DV_FIELDS(async_code::Knock, n)

namespace {

using async_code::Filler;
using async_code::Height;
using async_code::Knock;

constexpr uint16_t kAgent = 4;
constexpr int kFillers = 30000;

// The test's types as agents' code defines them for itself, and two functions that steps can run.
const std::string kCode = std::string("#include <unistd.h>\n") + kHeaders +
                          "namespace async_code { struct Height { float y; }; struct Filler { float values[250]; }; struct Knock { int n; }; }\n"
                          "static void falls(dv::World& w) { w.query<async_code::Height>().each([](dv::Id, async_code::Height& h) { h.y -= 1; }); }\n"
                          "static void rises(dv::World& w) { w.query<async_code::Height>().each([](dv::Id, async_code::Height& h) { h.y += 1; }); }\n";

// A snippet's asynchronous system, whose body has the entity as `id`.
std::string beside(const std::string& name, Id id, const std::string& body) {
    return kCode + top_level("system(\"" + name + "\", [](dv::World& w) { const dv::Id id = " + id_of(id) + "; " + body + " }, dv::asynchronous)");
}

// Adds one to the entity's count, hands that in, and waits until it should stop.
constexpr const char* kOneMore = "dv::pull(w); w.set(id, dv::StepRate{w.get<dv::StepRate>(id)->hz + 1}); dv::push(w); while (dv::wait(w)) {}";

// Has an asynchronous system do this on its copy, hand it in, and return; gives its name.
std::string begin_hand_in(AgentBoard& b, const std::string& changes) {
    static int n = 0;
    const std::string name = "hands in " + std::to_string(++n);
    compile_as(b, kAgent, beside(name, b.counted, "dv::pull(w); " + changes));
    return name;
}

void hand_in(AgentBoard& b, const std::string& changes) {
    const std::string name = begin_hand_in(b, changes);
    REQUIRE(b.step_until([&] { return !b.world->has_system(name); }));
}

float height(AgentBoard& b) {
    float y = -1;
    b.world->query<const Height>().each([&](Id, const Height& h) { y = h.y; });
    return y;
}

int fillers(AgentBoard& b) {
    int n = 0;
    b.world->query<const Filler>().each([&](Id, const Filler&) { ++n; });
    return n;
}

// Whether the process has slept for a while, as one does that waits for the board to make room.
bool sleeps(pid_t pid) {
    for (int i = 0; i < 20; ++i) {
        std::ifstream file("/proc/" + std::to_string(pid) + "/stat");
        std::string stat;
        std::getline(file, stat);
        const size_t name_ends = stat.rfind(") ");
        if (name_ends == std::string::npos || stat[name_ends + 2] != 'S') return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace

TEST_CASE("agent system: an agent's asynchronous one runs beside the steps, on a copy, until it returns") {
    AgentBoard b;
    REQUIRE(b.attach());
    const pid_t code_process = b.code_process_controller->host().pid();
    compile_as(b, kAgent, beside("counts", b.counted,
                                 "while (dv::pull(w)) { const float hz = w.get<dv::StepRate>(id)->hz; if (hz >= 50) { dv::code_process::print(\"it is 50\\n\"); return; } "
                                 "w.set(id, dv::StepRate{hz + 1}); dv::push(w); }"));
    CHECK(info_of(*b.world, "counts").asynchronous);
    CHECK(info_of(*b.world, "counts").author.agent == kAgent);
    CHECK(b.step_until([&] { return b.count() == 50; }));
    CHECK(b.step_until([&] { return !b.world->has_system("counts"); }));
    CHECK(b.notices("for agent 4: system counts: it is 50") == 1);
    CHECK(b.code_process_controller->host().pid() == code_process);
}

TEST_CASE("agent system: an agent's asynchronous one starts again from the top when the board opens again, unless it returned") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, kAgent, beside("stays", b.counted, kOneMore));
    compile_as(b, kAgent, beside("returns", b.other, "dv::pull(w); w.set(id, dv::StepRate{w.get<dv::StepRate>(id)->hz + 1});"));
    REQUIRE(b.step_until([&] { return b.count() == 1 && b.count(b.other) == 1 && !b.world->has_system("returns"); }));
    reopen(b);
    CHECK(info_of(*b.world, "stays").asynchronous);
    CHECK(b.step_until([&] { return b.count() == 2; }));
    CHECK(b.count(b.other) == 1);
}

TEST_CASE("agent system: an agent's asynchronous one that crashes ends alone and stays off until its code is replaced") {
    AgentBoard b;
    REQUIRE(b.attach());
    const size_t starts = b.code_process_controller->host().starts();
    compile_as(b, kAgent, beside("faulty", b.counted, "dv::pull(w); w.set(id, dv::StepRate{1}); dv::push(w); __builtin_trap();"));
    REQUIRE(b.step_until([&] { return info_of(*b.world, "faulty").crashed; }));
    CHECK(b.count() == 1);
    CHECK(b.notices("for agent 4: system faulty: its code crashed: killed by signal") == 1);
    CHECK(b.code_process_controller->host().starts() == starts);
    reopen(b);
    steps(b, 50);
    CHECK(info_of(*b.world, "faulty").crashed);
    CHECK(b.count() == 1);

    compile_as(b, kAgent, kCode + top_level("replace_system(\"faulty\", [](dv::World& w) { const dv::Id id = " + id_of(b.counted) + "; " + kOneMore + " })"));
    CHECK(b.step_until([&] { return b.count() == 2; }));
    CHECK(info_of(*b.world, "faulty").asynchronous);
    CHECK_FALSE(info_of(*b.world, "faulty").crashed);
}

TEST_CASE("agent system: an asynchronous one goes on when its program is told to stop with the node, ends with its board, and runs again when that opens") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, kAgent, beside("stays", b.counted, "dv::pull(w); w.set(id, dv::StepRate{float(getpid())}); dv::push(w); while (dv::wait(w)) {}"));
    REQUIRE(b.step_until([&] { return b.count() != 0; }));
    const pid_t program = pid_t(b.count());
    // As Ctrl-C, a service's stop and a closed terminal do, while its board is still in a step.
    for (const int stop : {SIGINT, SIGTERM, SIGHUP}) REQUIRE(kill(program, stop) == 0);
    steps(b, 100);
    CHECK_FALSE(info_of(*b.world, "stays").crashed);
    reopen(b);
    CHECK(b.step_until([&] { return pid_t(b.count()) != program; }));
    CHECK(kill(program, 0) != 0);
    CHECK_FALSE(info_of(*b.world, "stays").crashed);
}

TEST_CASE("agent system: a turn adds an asynchronous one, switches it off and on, gives it other code and removes it, but it has no how often") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const auto now = [&](const std::string& call) { return compile_as(b, kAgent, kHeaders + top_level("once([](dv::World& w) { " + call + " })")).output; };
    const auto adds = [&](const std::string& name, const std::string& by) {
        return "static void " + name + "(dv::World& w) { const dv::Id id = " + id_of(b.counted) + "; dv::pull(w); w.set(id, dv::StepRate{w.get<dv::StepRate>(id)->hz + " + by +
               "}); dv::push(w); while (dv::wait(w)) {} }\n";
    };
    compile_as(b, kAgent, kHeaders + adds("one", "1") + adds("ten", "10"));
    CHECK(now("w.system(\"adds\", one, dv::asynchronous);") == "");
    CHECK(info_of(w, "adds").asynchronous);
    CHECK(b.step_until([&] { return b.count() == 1; }));

    now("w.enable_system(\"adds\", false);");
    CHECK_FALSE(info_of(w, "adds").on);
    steps(b, 20);
    CHECK(b.count() == 1);
    now("w.enable_system(\"adds\", true);");
    CHECK(b.step_until([&] { return b.count() == 2; }));

    now("w.replace_system(\"adds\", ten);");
    CHECK(info_of(w, "adds").asynchronous);
    CHECK(b.step_until([&] { return b.count() == 12; }));

    CHECK(times(now("w.set_how_often(\"adds\", dv::every(2));"), "system adds is asynchronous and runs until it returns, so it has no how often to set") == 1);
    CHECK(info_of(w, "adds").how_often == HowOften{});

    now("w.remove_system(\"adds\");");
    CHECK_FALSE(w.has_system("adds"));
    reopen(b);
    CHECK_FALSE(w.has_system("adds"));
    CHECK(b.count() == 12);
}

TEST_CASE("agent system: an asynchronous one hands in a system that makes a box fall, other code for it, and its removal, and a restart keeps each") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const std::string hands_in = begin_hand_in(b, "w.set(w.create(" + id_of(b.root) + "), async_code::Height{1000}); w.system(\"moves\", falls);");
    REQUIRE(b.step_until([&] { return w.has_system("moves"); }));
    CHECK(info_of(w, "moves").author.agent == kAgent);
    CHECK(height(b) == 1000);
    // From the next step on it runs in each.
    b.step();
    CHECK(height(b) == 999);
    // Until it has left the board a restart runs it again, and it makes another box.
    REQUIRE(b.step_until([&] { return !w.has_system(hands_in); }));
    reopen(b);
    float was = height(b);
    steps(b, 10);
    CHECK(height(b) == was - 10);

    hand_in(b, "w.replace_system(\"moves\", rises);");
    was = height(b);
    steps(b, 10);
    CHECK(height(b) == was + 10);
    reopen(b);
    was = height(b);
    steps(b, 10);
    CHECK(height(b) == was + 10);

    hand_in(b, "w.remove_system(\"moves\");");
    CHECK_FALSE(w.has_system("moves"));
    was = height(b);
    reopen(b);
    CHECK_FALSE(w.has_system("moves"));
    steps(b, 10);
    CHECK(height(b) == was);
}

TEST_CASE("agent system: an asynchronous one hands in an observer of a component, which hears the board's steps, a restart keeps it, and a push removes it") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id box = w.create(b.root);
    w.set(box, Height{1});
    b.step();
    const auto hears = [&](float y) {
        w.set(box, Height{y});
        return b.step_until([&] { return b.count() == y; });
    };
    hand_in(b, "w.on_set<async_code::Height>(\"sees\", [](dv::World& w, dv::Id, const async_code::Height& h) { w.set(" + id_of(b.counted) + ", dv::StepRate{h.y}); });");
    CHECK(b.count() == 0);
    CHECK(hears(7));
    reopen(b);
    CHECK(hears(8));

    hand_in(b, "w.remove_observer(\"sees\");");
    w.set(box, Height{9});
    steps(b, 20);
    CHECK(b.count() == 8);
    reopen(b);
    w.set(box, Height{10});
    steps(b, 20);
    CHECK(b.count() == 8);
}

TEST_CASE("agent system: an asynchronous one's own observer of an event stays on its copy, and a system that it hands in to run once adds one to the board") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    hand_in(b, "w.system(\"adds it\", [](dv::World& w) { w.on<async_code::Knock>(\"hears\", [](dv::World& w, dv::Id id, const async_code::Knock& k) "
               "{ w.write<dv::StepRate>(id)->hz += float(k.n); }); }, dv::once());");
    REQUIRE(b.step_until([&] { return !w.has_system("adds it"); }));
    w.emit(b.counted, Knock{3});
    CHECK(b.step_until([&] { return b.count() == 3; }));

    // Removed there, its own goes and the board's stays.
    hand_in(b, "w.on<async_code::Knock>(\"hears\", [](dv::World&, dv::Id, const async_code::Knock&) {}); w.remove_observer(\"hears\");");
    w.emit(b.counted, Knock{4});
    CHECK(b.step_until([&] { return b.count() == 7; }));

    hand_in(b, "w.remove_observer(\"hears\");");
    w.emit(b.counted, Knock{5});
    steps(b, 20);
    CHECK(b.count() == 7);
}

TEST_CASE("agent system: what an asynchronous one hands in under a taken name is refused and its author told, and the rest of the push is written") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id theirs = counter(b);
    compile_as(b, 7, call_snippet("system", "taken", theirs, "r->hz += 1;"));
    hand_in(b, "w.set(w.create(" + id_of(b.root) + "), async_code::Height{1000}); w.system(\"taken\", falls); w.system(\"free\", falls); w.set(id, dv::StepRate{5});");
    CHECK(b.notices("a system named taken already runs on the board: it is agent 7's. This one is not added") == 1);
    CHECK(b.count() == 5);
    const auto each_runs_for_its_own = [&] {
        CHECK(info_of(w, "taken").author.agent == 7);
        CHECK(info_of(w, "free").author.agent == kAgent);
        const float was = b.count(theirs), high = height(b);
        steps(b, 10);
        CHECK(b.count(theirs) == was + 10);
        CHECK(height(b) == high - 10);
    };
    each_runs_for_its_own();
    reopen(b);
    each_runs_for_its_own();
}

TEST_CASE("agent system: an asynchronous one hands in settings, a system of an entity it made, and another asynchronous one") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    hand_in(b, "const dv::Id box = w.create(" + id_of(b.root) + "); w.set(box, async_code::Height{0}); "
               "w.system(box, \"its own\", [](dv::World& w, dv::Id box) { w.write<async_code::Height>(box)->y += 1; }); "
               "w.system(\"adds\", [](dv::World& w) { const dv::Id id = " + id_of(b.other) + "; " + std::string(kOneMore) + " w.set(id, dv::StepRate{100}); }, dv::asynchronous);");
    CHECK(info_of(w, "its own").entity);
    CHECK(b.step_until([&] { return height(b) >= 5; }));
    CHECK(info_of(w, "adds").asynchronous);
    CHECK(b.step_until([&] { return b.count(b.other) == 1; }));

    hand_in(b, "w.set_how_often(\"its own\", dv::every(3)); w.enable_system(\"its own\", false); w.remove_system(\"adds\");");
    CHECK(info_of(w, "its own").how_often == every(3));
    CHECK_FALSE(info_of(w, "its own").on);
    CHECK_FALSE(w.has_system("adds"));
    // It was asked to stop, and hands in the rest.
    CHECK(b.step_until([&] { return b.count(b.other) == 100; }));
    reopen(b);
    CHECK(info_of(w, "its own").how_often == every(3));
    CHECK_FALSE(info_of(w, "its own").on);
    CHECK_FALSE(w.has_system("adds"));
}

TEST_CASE("agent system: an asynchronous one starts again with its new code when a component that it uses gets new fields") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, kAgent, kHeaders + std::string("struct Speed { float x = 0; };\n"));
    compile_as(b, kAgent, kHeaders + top_level("system(\"moves\", [](dv::World& w) { const dv::Id id = " + id_of(b.counted) + "; dv::pull(w); w.set(id, Speed{}); "
                                               "w.set(id, dv::StepRate{w.get<dv::StepRate>(id)->hz + sizeof(Speed)}); dv::push(w); "
                                               "while (dv::wait(w, 0.001)) { w.write<Speed>(id)->x += 1; dv::push(w); } }, dv::asynchronous)"));
    compile_as(b, kAgent, beside("uses no speed", b.other, kOneMore));
    REQUIRE(b.step_until([&] { return b.count() == 4 && b.count(b.other) == 1; }));
    compile_as(b, 7, kHeaders + std::string("struct Speed { float x = 0, y = 0; };\n"));
    CHECK(b.step_until([&] { return b.count() == 4 + 8; }));
    CHECK(b.notices("older layout") == 0);
    CHECK(info_of(*b.world, "moves").author.agent == kAgent);
    CHECK(b.count(b.other) == 1);
}

TEST_CASE("agent system: of a push whose system ends in the middle of it the board writes nothing, and of one that was whole everything") {
    AgentBoard b;
    REQUIRE(b.attach());
    const std::string fills = "dv::pull(w); w.set(id, dv::StepRate{float(getpid())}); dv::push(w); for (int i = 0; i < " + std::to_string(kFillers) + "; ++i) w.set(w.create(" + id_of(b.root) +
                              "), async_code::Filler{}); w.system(\"moves\", falls); dv::push(w); ";
    SUBCASE("in the middle") {
        compile_as(b, kAgent, beside("fills", b.counted, fills + "while (dv::wait(w)) {}"));
        REQUIRE(b.step_until([&] { return b.count() != 0; }));
        const pid_t pid = pid_t(b.count());
        // While the board stands still the push fills all the room there is, and waits for more.
        const auto late = std::chrono::steady_clock::now() + kPatience;
        while (!sleeps(pid)) REQUIRE(std::chrono::steady_clock::now() < late);
        steps(b, 3);
        kill(pid, SIGKILL);
        REQUIRE(b.step_until([&] { return info_of(*b.world, "fills").crashed; }));
        steps(b, 50);
        CHECK(fillers(b) == 0);
        CHECK_FALSE(b.world->has_system("moves"));
    }
    SUBCASE("right after it") {
        compile_as(b, kAgent, beside("fills", b.counted, fills + "__builtin_trap();"));
        REQUIRE(b.step_until([&] { return info_of(*b.world, "fills").crashed; }));
        CHECK(fillers(b) == kFillers);
        CHECK(b.world->has_system("moves"));
    }
}
