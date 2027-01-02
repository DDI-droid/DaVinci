#include <doctest/doctest.h>
#include <string>
#include <vector>

#include "agent_board.hpp"
#include "agent/agents.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/voice.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/payloads.hpp"

namespace {
using namespace agent_board;

Id interaction(AgentBoard& b, Id ipad) {
    Id result;
    b.world->query<const agents::Identity>().each([&](Id id, const agents::Identity& identity) {
        if (identity.ipad == ipad) result = id;
    });
    return result;
}

std::string text(World& w, Hash128 hash) {
    const auto* bytes = w.payloads().get(hash);
    return bytes ? std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size()) : std::string{};
}

TEST_CASE("voice agent: the iPad interaction agent has four explicit wires and accepts heard words") {
    AgentBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 81;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(ipad);
    REQUIRE(b.step_until([&] { return bool(interaction(b, ipad)); }));
    const Id agent = interaction(b, ipad);
    REQUIRE(b.world->has<SendTo<voice::Words>>(agent));
    REQUIRE(b.world->has<SendTo<voice::Spoken>>(agent));
    REQUIRE(b.world->has<SendTo<voice::Speak>>(agent));
    REQUIRE(b.world->has<SendTo<voice::Hush>>(agent));
    CHECK(b.world->get<SendTo<voice::Words>>(agent)->machine == kMainMachine);
    CHECK(b.world->get<SendTo<voice::Spoken>>(agent)->machine == kMainMachine);
    CHECK(b.world->get<SendTo<voice::Speak>>(agent)->machine == ipad);
    CHECK(b.world->get<SendTo<voice::Hush>>(agent)->machine == ipad);
    auto& w = *b.world;
    const auto words = w.payloads().put("hello", 5, w.step_number());
    w.emit(agent, voice::Words{words, 0, 1});
    REQUIRE(b.step_until([&] { const auto* h = w.get<agents::History>(agent); return h && h->talking; }));
    CHECK(text(w, w.get<agents::History>(agent)->words) == "hello");
    const auto empty = w.payloads().put("", 0, w.step_number());
    w.emit(agent, voice::Words{empty, 0, 0});
    REQUIRE(b.step_until([&] { const auto* h = w.get<agents::History>(agent); return h && !h->talking && !h->words; }));
    w.emit(agent, voice::Words{words, 1, 0});
    REQUIRE(b.step_until([&] { const auto* h = w.get<agents::History>(agent); return h && h->count == 1; }));
    agents::Message answer;
    answer.from = agent;
    answer.kind = uint8_t(agents::Kind::Speech);
    answer.input = w.get<agents::History>(agent)->input;
    answer.call = 1;
    answer.text = w.payloads().put("yes. ", 5, w.step_number());
    REQUIRE(w.send(agent, answer));
    REQUIRE(b.step_until([&] { return w.get<agents::History>(agent)->count == 2; }));
    const auto spoken = w.payloads().put("yes", 3, w.step_number());
    w.emit(agent, voice::Spoken{1, spoken});
    REQUIRE(b.step_until([&] { return w.get<agents::History>(agent)->count == 3; }));
    const auto* entry = w.get<agents::Entry>(w.get<agents::History>(agent)->last);
    REQUIRE(entry);
    CHECK(entry->kind == uint8_t(agents::Kind::Heard));
    CHECK(text(w, entry->text) == "yes");
    w.emit(agent, voice::Spoken{1, spoken});
    const auto after = w.step_number() + 5;
    REQUIRE(b.step_until([&] { return w.step_number() >= after; }));
    CHECK(w.get<agents::History>(agent)->count == 3);
}

TEST_CASE("voice agent: streamed speech becomes numbered sentences, not pieces") {
    AgentBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 82;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(b.step_until([&] { return bool(interaction(b, ipad)); }));
    const Id agent = interaction(b, ipad);
    auto& w = *b.world;
    std::vector<std::pair<uint64_t, std::string>> speech;
    w.on<voice::Speak>([&](World& world, Id id, const voice::Speak& speak) {
        if (id == agent) speech.emplace_back(speak.number, text(world, speak.text));
    });
    agents::Message message;
    message.from = agent;
    message.kind = uint8_t(agents::Kind::Speech);
    message.call = 12;
    const auto send = [&](const std::string& piece) {
        message.text = w.payloads().put(piece.data(), piece.size(), w.step_number());
        REQUIRE(w.send(agent, message));
    };
    send("Hello");
    send(" there. How");
    send(" are you?");
    REQUIRE(b.step_until([&] { return speech.size() == 2; }));
    CHECK(speech[0].second == "Hello there.");
    CHECK(speech[1].second == "How are you?");
    CHECK(speech[1].first == speech[0].first + 1);
    send("Value is 3.");
    send("14 now. Yes!");
    REQUIRE(b.step_until([&] { return speech.size() == 4; }));
    CHECK(speech[2].second == "Value is 3.14 now.");
    CHECK(speech[3].second == "Yes!");
}
TEST_CASE("voice agent: interruption hushes and stale speech cannot resume over the user") {
    AgentBoard b;
    REQUIRE(b.attach());
    MachineArrived arrived{};
    arrived.kind = MachineKind::IPad;
    arrived.key[0] = 83;
    const Id ipad = machines::pair(*b.world, arrived);
    REQUIRE(b.step_until([&] { return bool(interaction(b, ipad)); }));
    const Id agent = interaction(b, ipad);
    auto& w = *b.world;
    std::vector<std::string> heard;
    int hushes = 0;
    w.on<voice::Speak>([&](World& world, Id id, const voice::Speak& event) {
        if (id == agent) heard.push_back(text(world, event.text));
    });
    w.on<voice::Hush>([&](World&, Id id, const voice::Hush&) { if (id == agent) ++hushes; });
    agents::Message answer;
    answer.from = agent;
    answer.kind = uint8_t(agents::Kind::Speech);
    answer.call = 1;
    answer.text = w.payloads().put("Before. ", 8, w.step_number());
    REQUIRE(w.send(agent, answer));
    REQUIRE(b.step_until([&] { return heard.size() == 1; }));
    const auto words = w.payloads().put("stop", 4, w.step_number());
    w.emit(agent, voice::Words{words, 0, 1});
    answer.text = w.payloads().put("Old.", 4, w.step_number());
    REQUIRE(w.send(agent, answer));
    REQUIRE(b.step_until([&] { const auto* h = w.get<agents::History>(agent); return hushes >= 2 && h && h->talking; }));
    CHECK(heard == std::vector<std::string>{"Before."});
    w.emit(agent, voice::Words{words, 1, 0});
    REQUIRE(b.step_until([&] { const auto* h = w.get<agents::History>(agent); return h && !h->talking && h->count >= 2; }));
    answer.input = w.get<agents::History>(agent)->input;
    answer.call = 2;
    answer.text = w.payloads().put("After. ", 7, w.step_number());
    REQUIRE(w.send(agent, answer));
    REQUIRE(b.step_until([&] { return heard.size() == 2; }));
    CHECK(heard[1] == "After.");
}
} // namespace
