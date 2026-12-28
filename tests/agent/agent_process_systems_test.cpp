// The agents' own systems, which all run in the agent process, each on a copy of its own.
#include <doctest/doctest.h>
#include <signal.h>

#include <string>

#include "agent_code.hpp"
#include "test_code_process.hpp"

using namespace agent_board;
using agent_test::Counter;

namespace {

constexpr uint16_t kAgent = 4;

HostSettings with_systems() {
    HostSettings settings = test_settings();
    settings.agent_program = DV_TEST_AGENT_PROCESS;
    // The limit counts all the room that a copy may ever take.
    settings.memory_limit = 0;
    return settings;
}

// A board with the counter that the systems of the test's agent process change.
struct Board : AgentBoard {
    Id id;

    Board() : AgentBoard(with_systems()) {
        id = world->create();
        world->set(id, Counter{});
        REQUIRE(attach());
    }
    void run(const std::string& system) { code_process_controller->run_in_agent_process(system, system, kAgent); }
    pid_t agent_process() const { return code_process_controller->host().agent_process().pid(); }
    uint64_t value() const { return world->get<Counter>(id)->value; }
    // Of the counters that were made under it, those with this value.
    int made(uint64_t value) const {
        int n = 0;
        world->children(id, [&](Id child) { n += world->get<Counter>(child)->value == value; });
        return n;
    }
};

} // namespace

TEST_CASE("agent system: one of the agents' own runs in the agent process, on a copy, until it returns, while agents' code compiles there") {
    Board b;
    const pid_t agent_process = b.agent_process();
    REQUIRE(agent_process > 0);
    b.run("counts to 50");
    CHECK(info_of(*b.world, "counts to 50").asynchronous);
    CHECK(info_of(*b.world, "counts to 50").author.agent == kAgent);
    CHECK(b.compile(system_snippet("runs", b.counted, "r->hz += 1;")).ok);
    CHECK(b.step_until([&] { return b.value() == 50; }));
    CHECK(b.step_until([&] { return !b.world->has_system("counts to 50"); }));
    CHECK(b.agent_process() == agent_process);
}

TEST_CASE("agent system: none of the agents' own hands in what another is in the middle of, and one that throws ends alone and its author is told") {
    Board b;
    b.run("keeps a change to itself");
    REQUIRE(b.step_until([&] { return b.made(1) == 1; }));
    b.run("throws");
    b.run("makes and ends");
    CHECK(b.step_until([&] { return b.made(7) == 1 && info_of(*b.world, "throws").crashed; }));
    CHECK(b.notices("for agent 4: system throws crashed: it threw: no such model") == 1);
    CHECK(b.value() == 0);
    b.world->remove_system("keeps a change to itself");
    // The rest is handed in as it ends.
    CHECK(b.step_until([&] { return b.value() == 1000; }));
}

TEST_CASE("agent system: the agents' own start again with a new agent process, and end with the board's agent code") {
    Board b;
    b.run("adds one and waits");
    REQUIRE(b.step_until([&] { return b.value() == 1; }));
    REQUIRE(b.agent_process() > 0);
    kill(b.agent_process(), SIGKILL);
    CHECK(b.step_until([&] { return b.value() == 2; }));
    CHECK_FALSE(info_of(*b.world, "adds one and waits").crashed);
    b.code_process_controller.reset();
    CHECK_FALSE(b.world->has_system("adds one and waits"));
    steps(b, 5);
    b.open(with_systems());
    REQUIRE(b.attach());
    b.run("adds one and waits");
    CHECK(b.step_until([&] { return b.value() == 3; }));
}

TEST_CASE("agent system: what one of the agents' own asks of the board's systems is done with its push") {
    Board b;
    compile_as(b, 7, call_snippet("system", "lifts", b.counted, "r->hz += 1;"));
    CHECK(b.world->has_system("lifts"));
    b.run("removes lifts");
    CHECK(b.step_until([&] { return b.made(7) == 1; }));
    CHECK_FALSE(b.world->has_system("lifts"));
}
