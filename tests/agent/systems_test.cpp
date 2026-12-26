#include <doctest/doctest.h>

#include <stdexcept>

#include "agent/behaviors.hpp"
#include "agent_board.hpp"

using namespace dv;
using namespace dv::board_process;

using namespace agent_board;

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
    CHECK(b.board_process_controller->systems().behavior("grow") == r.registered.systems[0].behavior);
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

TEST_CASE("agent system: a later snippet's code for the same name takes over at the next step, in the same place") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult one = b.compile(system_snippet("grow", b.counted, "r->hz += 1;"));
    REQUIRE_MESSAGE(one.ok, one.diagnostics);
    std::vector<float> after;
    b.world->system_after("grow", "test.after", [&](World&) { after.push_back(b.count()); });
    CompileResult ten = b.compile(system_snippet("grow", b.counted, "r->hz += 10;"));
    REQUIRE_MESSAGE(ten.ok, ten.diagnostics);
    REQUIRE(ten.registered.systems.size() == 1);
    CHECK(ten.registered.systems[0].behavior != one.registered.systems[0].behavior);
    CHECK(b.board_process_controller->systems().behavior("grow") == ten.registered.systems[0].behavior);

    b.before.clear();
    after.clear();
    for (int i = 0; i < 3; ++i) b.step();
    REQUIRE(after.size() == 3);
    for (size_t i = 0; i < 3; ++i) CHECK(after[i] == b.before[i] + 10);
}

TEST_CASE("agent system: one that crashes the board process is disabled; the others come back with the fresh process") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("steady", b.counted, "r->hz += 1;")).ok);
    CompileResult boom = b.compile("#include <cstdlib>\n" + system_snippet("boom", b.other, "r->hz += 1; if (r->hz >= 3) std::abort();"));
    REQUIRE_MESSAGE(boom.ok, boom.diagnostics);
    uint64_t crashed = boom.registered.systems.at(0).behavior;

    REQUIRE(b.step_until([&] { return b.board_process_controller->host().disabled(crashed); }));
    CHECK(b.board_process_controller->host().session().disabled == std::vector<uint64_t>{crashed});
    CHECK(b.notices("behavior " + std::to_string(crashed) + " is disabled") == 1);
    CHECK(b.count(b.other) == 3);

    REQUIRE(b.attach());
    float steady = b.count();
    for (int i = 0; i < 5; ++i) b.step();
    CHECK(b.count() == steady + 5);
    CHECK(b.count(b.other) == 3);
    CHECK(b.board_process_controller->host().starts() == 2);
}

TEST_CASE("agent system: a snippet that fails after registering one leaves no system behind, here or in the fresh process") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string failing = std::string(kHeaders) + "static int dv_registers = (dv::board_process::system(\"ghost\", [](dv::World& w) { w.write<dv::StepRate>(" +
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
    b.board_process_controller.reset();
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
    CHECK(b.board_process_controller->systems().behavior("taken") == 0);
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
    CHECK(b.board_process_controller->host().session().disabled.empty());
}
