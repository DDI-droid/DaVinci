#include <doctest/doctest.h>
#include <signal.h>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "davinci/lib/machines.hpp"

using namespace agent_board;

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
