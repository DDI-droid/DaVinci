#include <cstring>
#include <string>

#include <doctest/doctest.h>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "davinci/lib/machines.hpp"
#include "played_model.hpp"

using namespace agent_board;

namespace {

HostSettings work_settings() {
    HostSettings settings = test_settings();
    settings.agent_program = DV_PLAYED_AGENT_PROCESS;
    return settings;
}

struct WorkBoard : AgentBoard {
    WorkBoard() : AgentBoard(work_settings()) {}

    Id ipad_agent(unsigned char key) {
        MachineArrived arrived{};
        arrived.kind = MachineKind::IPad;
        arrived.key[0] = key;
        const Id ipad = machines::pair(*world, arrived);
        if (!ipad) return {};
        Id found;
        if (!step_until([&] {
                world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
                    if (identity.ipad == ipad) found = id;
                });
                return bool(found);
            })) return {};
        return found;
    }

    void script(Id agent, const agents::ModelScript& script) {
        const auto bytes = agents::encode_script(script);
        const Hash128 hash = world->payloads().put(bytes.data(), bytes.size(), world->step_number());
        auto identity = *world->get<agents::Identity>(agent);
        identity.model = hash;
        world->set(agent, identity);
    }

    bool entry(Id agent, agents::Kind kind, const std::string& text) {
        const auto* history = world->get<agents::History>(agent);
        Id next = history ? history->last : Id{};
        for (uint64_t n = history ? history->count : 0; n && next; --n) {
            const auto* value = world->get<agents::Entry>(next);
            if (!value) return false;
            const auto snapshot = *value;
            const auto* bytes = world->payloads().fetch(snapshot.text, world->step_number());
            if (bytes && snapshot.kind == uint8_t(kind) &&
                std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size()) == text) return true;
            next = snapshot.previous;
        }
        return false;
    }

    Id named(const char* name) {
        Id found;
        world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
            if (std::strncmp(identity.name, name, sizeof(identity.name)) == 0) found = id;
        });
        return found;
    }
};

} // namespace

TEST_CASE("work: a person's structured turn speaks and creates named work") {
    WorkBoard b;
    REQUIRE(b.attach());
    const Id interaction = b.ipad_agent(81);
    REQUIRE(interaction);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {},
                      R"({"say":"I'll make a sun.","send":[{"work":"sun","text":"Make a sun"}],"act":[],"remember":[],"drop":[],"stop":[]})"}}};
    b.script(interaction, script);
    REQUIRE(agents::converse(*b.world, interaction, "Make a sun", 0, true, false));
    CHECK(b.step_until([&] { return b.entry(interaction, agents::Kind::Speech, "I'll make a sun."); }));
    CHECK(b.named("sun"));
}

TEST_CASE("work: two iPads can each send to the same named work") {
    WorkBoard b;
    REQUIRE(b.attach());
    const Id first = b.ipad_agent(82), second = b.ipad_agent(83);
    REQUIRE(first);
    REQUIRE(second);
    agents::ModelScript script;
    script.calls = {{{0, agents::ModelEventKind::Text, {},
                      R"({"say":"","send":[{"work":"sun","text":"Make it yellow"}],"act":[],"remember":[],"drop":[],"stop":[]})"}}};
    b.script(first, script);
    b.script(second, script);
    REQUIRE(agents::converse(*b.world, first, "Make it yellow", 0, true, false));
    REQUIRE(agents::converse(*b.world, second, "Make it yellow", 0, true, false));
    REQUIRE(b.step_until([&] { return bool(b.named("sun")); }));
    const Id work = b.named("sun");
    CHECK(b.step_until([&] { return b.entry(work, agents::Kind::Message, "Make it yellow"); }));
}
