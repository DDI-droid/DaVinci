// Events that name large bytes by hash, such as the words of a message, between machines on real stacks.
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include "sync_rig.hpp"
#include "wires_rig.hpp"

namespace quic_test {
namespace {

using dv::Hash128;
using Numbers = std::vector<uint64_t>;

constexpr size_t kLong = 5'000'000;
// Far more than a machine sends beside an event or two.
constexpr uint64_t kLittle = 100'000;

// Every step frees what nothing has used for a few.
dv::sync::Timing freed_soon() {
    dv::sync::Timing timing;
    timing.summary_every = 1;
    timing.payload_grace = 20;
    return timing;
}

Hash128 say(World& w, Id entity, uint64_t number, const Bytes& words) {
    const Hash128 named = w.payloads().put(words.data(), words.size());
    w.emit(entity, Said{number, named});
    return named;
}

TEST_CASE("wire: an event with 5 MB of words is heard once, its words whole in the observer, and both machines free them later") {
    Rig r(false, freed_soon());
    const Id entity = r.wired<Said>(kMainMachine);
    r.forest.run(int(freed_soon().payload_grace));
    const Bytes words = bytes(kLong, 1);
    const auto said_at = std::chrono::steady_clock::now();
    const Hash128 named = say(r.pw(), entity, 1, words);
    REQUIRE(r.forest.until([&] { return !r.main.said.empty(); }));
    MESSAGE("5 MB of words were heard after " << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - said_at).count() << " ms");
    r.forest.run(kSettle);
    CHECK(r.main.said == Numbers{1});
    CHECK((r.main.words.front() == words));
    CHECK(r.forest.until([&] { return !r.pw().payloads().has(named) && !r.w().payloads().has(named); }));
}

TEST_CASE("wire: an event's words arrive whole although its machine frees them while they are under way, and stores others") {
    Rig r;
    const Id entity = r.wired<Said>(kMainMachine);
    const Bytes words = bytes(kLong, 1), others = bytes(kLong, 2);
    const Hash128 named = say(r.pw(), entity, 1, words);
    r.pw().step();
    r.pw().payloads().sweep(r.pw().step_number(), 0);
    REQUIRE(!r.pw().payloads().has(named));
    r.pw().payloads().put(others.data(), others.size(), r.pw().step_number());
    r.settled([&] { return !r.main.said.empty(); });
    CHECK((r.main.words == std::vector<Bytes>{words}));
}

TEST_CASE("wire: events after one with 5 MB of words are heard after it, with words and without") {
    Rig r;
    const Id entity = r.wired<Said>(kMainMachine);
    const Bytes first = bytes(kLong, 1), third = bytes(100, 3);
    say(r.pw(), entity, 1, first);
    r.pw().emit(entity, Said{2, {}});
    say(r.pw(), entity, 3, third);
    r.settled([&] { return r.main.said.size() == 3; });
    CHECK(r.main.said == Numbers{1, 2, 3});
    CHECK((r.main.words == std::vector<Bytes>{first, {}, third}));
}

TEST_CASE("wire: a link that goes while an event's words are under way loses both, and neither machine keeps anything of them") {
    Rig r(true, freed_soon());
    const Id entity = r.wired<Said>(kMainMachine);
    const auto sent = [&] { return stats_to(r.pad.machine, r.pad_machine, kMainMachine).bytes_sent; };
    const auto missed = [&] { return undelivered(r.pad.machine, r.pad_machine, kMainMachine); };
    const uint64_t before = sent();
    const Hash128 named = say(r.pw(), entity, 1, bytes(10 * kLong, 1));
    REQUIRE(r.forest.until([&] { return sent() > before + kLong / 5; }));
    r.relay->block(true);
    REQUIRE(missed() > 0);
    // After its idle timeout the iPad connects again, at the main node's own address and not through the relay.
    REQUIRE(r.forest.until([&] { return missed() == 0; }));
    r.pw().emit(entity, Said{2, {}});
    r.settled([&] { return !r.main.said.empty(); });
    CHECK(r.main.said == Numbers{2});
    CHECK(r.forest.until([&] { return !r.pw().payloads().has(named) && !r.w().payloads().has(named); }));
}

TEST_CASE("wire: words that crossed a link once aren't sent over it again, in either direction") {
    Rig r;
    const Id there = r.wired<Said>(kMainMachine), back = r.wired<Said>(r.pad_machine);
    const Bytes words = bytes(kLong, 1);
    say(r.pw(), there, 1, words);
    r.settled([&] { return r.main.said.size() == 1; });
    const uint64_t pad_sent = stats_to(r.pad.machine, r.pad_machine, kMainMachine).bytes_sent;
    const uint64_t main_sent = stats_to(r.main.machine, kMainMachine, r.pad_machine).bytes_sent;
    say(r.pw(), there, 2, words);
    say(r.w(), back, 3, words);
    r.settled([&] { return r.main.said.size() == 3 && r.pad.said.size() == 3; });
    CHECK((r.main.words == std::vector<Bytes>{words, words, words}));
    CHECK((r.pad.words == std::vector<Bytes>{words, words, words}));
    CHECK(stats_to(r.pad.machine, r.pad_machine, kMainMachine).bytes_sent - pad_sent < kLittle);
    CHECK(stats_to(r.main.machine, kMainMachine, r.pad_machine).bytes_sent - main_sent < kLittle);
}

TEST_CASE("wire: an event that names bytes of a component both machines hold doesn't carry them") {
    Rig r;
    r.w().type<Shape>();
    const Id entity = r.wired<Said>(kMainMachine);
    const Bytes outline = bytes(kLong, 1);
    const Hash128 named = r.w().payloads().put(outline.data(), outline.size());
    r.w().set(entity, Shape{named});
    REQUIRE(r.forest.until([&] { return r.pw().has<Shape>(entity) && r.pw().payloads().has(named); }));
    const uint64_t before = stats_to(r.pad.machine, r.pad_machine, kMainMachine).bytes_sent;
    r.pw().emit(entity, Said{1, named});
    r.settled([&] { return !r.main.said.empty(); });
    CHECK((r.main.words == std::vector<Bytes>{outline}));
    CHECK(stats_to(r.pad.machine, r.pad_machine, kMainMachine).bytes_sent - before < kLittle);
}

TEST_CASE("wire: an event on an entity that the main node takes only once its bytes are there is heard then, and those raised after it follow") {
    Rig r;
    r.w().type<Shape>();
    const Id known = r.wired<Ping>(kMainMachine);
    std::vector<Id> heard;
    r.w().on<Ping>([&](World& w, Id id, const Ping&) { heard.push_back(w.alive(id) ? id : Id{}); });
    const Bytes outline = bytes(kLong, 1);
    const Id made = r.pw().create(dv::machines::board_of(r.pw(), r.pad_machine));
    r.pw().set(made, Shape{r.pw().payloads().put(outline.data(), outline.size())});
    r.pw().set(made, SendTo<Ping>{kMainMachine});
    r.pw().emit(made, Ping{1});
    r.pw().emit(known, Ping{2});
    CHECK(r.forest.until([&] { return r.w().alive(made) && !heard.empty(); }));
    r.forest.run(kSettle);
    CHECK(heard == std::vector<Id>{made, known});
}

TEST_CASE("wire: an event on an entity that the iPad takes only once its bytes are there is heard then, and those raised after it follow") {
    Rig r;
    r.w().type<Shape>();
    const Id known = r.wired<Ping>(r.pad_machine);
    std::vector<Id> heard;
    r.pw().on<Ping>([&](World& w, Id id, const Ping&) { heard.push_back(w.alive(id) ? id : Id{}); });
    const Bytes outline = bytes(kLong, 1);
    const Id made = r.w().create(dv::machines::board_of(r.w(), r.pad_machine));
    r.w().set(made, Shape{r.w().payloads().put(outline.data(), outline.size())});
    r.w().set(made, SendTo<Ping>{r.pad_machine});
    r.w().emit(made, Ping{1});
    r.w().emit(known, Ping{2});
    CHECK(r.forest.until([&] { return r.pw().alive(made) && heard.size() >= 2; }));
    r.forest.run(kSettle);
    CHECK(heard == std::vector<Id>{made, known});
}

TEST_CASE("wire: an event on an entity that the main node deletes while the iPad waits for its bytes does nothing, and those raised after it follow") {
    Rig r;
    r.w().type<Shape>();
    const Id known = r.wired<Ping>(r.pad_machine);
    const Id made = r.w().create(dv::machines::board_of(r.w(), r.pad_machine));
    r.w().set(made, Shape{Hash128{1, 2}});
    r.w().set(made, SendTo<Ping>{r.pad_machine});
    r.w().emit(made, Ping{1});
    r.w().emit(known, Ping{2});
    r.forest.run(kSettle);
    CHECK(r.pad.pings.empty());
    r.w().destroy(made);
    CHECK(r.forest.until([&] { return !r.pad.pings.empty(); }));
    r.forest.run(kSettle);
    CHECK(r.pad.pings == std::vector<uint32_t>{2});
}

TEST_CASE("wire: an event that waits for state stays when words are nowhere that an event dropped before it named") {
    Rig r(false, unchecked());
    r.w().type<SendTo<Ping>>();
    const Id deleted = r.wired<Said>(kMainMachine);
    const auto main_steps = [&] {
        for (int i = 0; i < kSettle; ++i) {
            r.w().step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    hold_state(r.pw(), r.pad_machine);
    const Id made = r.pw().create(dv::machines::board_of(r.pw(), r.pad_machine));
    r.pw().set(made, SendTo<Ping>{kMainMachine});
    r.pw().emit(deleted, Said{1, Hash128{1, 2}});
    r.pw().emit(made, Ping{2});
    r.pw().step();
    // The iPad answers only once it steps again.
    main_steps();
    r.w().destroy(deleted);
    main_steps();
    r.forest.run(kSettle);
    CHECK(r.main.pings.empty());
    send_state(r.pw(), r.pad_machine);
    CHECK(r.forest.until([&] { return !r.main.pings.empty(); }));
    CHECK(r.main.pings == std::vector<uint32_t>{2});
    CHECK(r.main.said.empty());
}

TEST_CASE("wire: an event from the main node brings the words that a component outside the iPad's tree names, without being asked for them") {
    Rig r;
    r.w().type<Shape>();
    const Id entity = r.wired<Said>(r.pad_machine);
    const Bytes words = bytes(100, 1);
    const Hash128 named = r.w().payloads().put(words.data(), words.size());
    r.w().set(r.w().create(), Shape{named});
    r.forest.run(kSettle);
    REQUIRE(r.w().payloads().refs(named) == 1);
    r.w().emit(entity, Said{1, named});
    r.w().step();
    // It can't answer a request any more.
    r.w().enable_system("dv.send_events", false);
    REQUIRE(r.forest.until([&] { return !r.pad.said.empty(); }));
    CHECK((r.pad.words == std::vector<Bytes>{words}));
}

TEST_CASE("wire: over a direct connection each event brings the words that a component of its machine names, without being asked for them") {
    DirectRig r;
    r.main.world().type<Shape>();
    const Id there = r.wired<Said>(r.x, r.xe, r.ye), back = r.wired<Said>(r.y, r.ye, r.xe);
    const auto shaped = [&](Wired& on, Id entity, const Bytes& words) {
        const Hash128 named = r.main.world().payloads().put(words.data(), words.size());
        r.main.world().set(entity, Shape{named});
        REQUIRE(r.forest.until([&] { return on.world().has<Shape>(entity) && on.world().payloads().has(named) && on.world().payloads().refs(named) == 1; }));
        return named;
    };
    const Bytes of_x = bytes(100, 1), of_y = bytes(100, 2);
    const Hash128 x_named = shaped(r.x, there, of_x), y_named = shaped(r.y, back, of_y);
    r.main.world().enable_system("dv.receive_events", false);
    r.x.world().emit(there, Said{1, x_named});
    r.y.world().emit(back, Said{2, y_named});
    for (Wired* from : {&r.x, &r.y}) {
        from->world().step();
        // It can't answer a request any more.
        from->world().enable_system("dv.send_events", false);
    }
    // Each hears its own event first.
    REQUIRE(r.forest.until([&] { return r.x.said.size() == 2 && r.y.said.size() == 2; }));
    CHECK((r.x.words == std::vector<Bytes>{of_x, of_y}));
    CHECK((r.y.words == std::vector<Bytes>{of_y, of_x}));
}

TEST_CASE("wire: an event waits for words the other side had and freed since, and the events after it wait with it") {
    Rig r(false, freed_soon());
    const Id entity = r.wired<Said>(kMainMachine);
    const Bytes words = bytes(kLong, 1);
    const Hash128 named = say(r.pw(), entity, 1, words);
    r.pw().payloads().pin(named, true);
    r.settled([&] { return r.main.said.size() == 1; });
    REQUIRE(r.forest.until([&] { return !r.w().payloads().has(named); }));
    r.pw().emit(entity, Said{2, named});
    r.pw().emit(entity, Said{3, {}});
    r.settled([&] { return r.main.said.size() == 3; });
    CHECK(r.main.said == Numbers{1, 2, 3});
    CHECK((r.main.words == std::vector<Bytes>{words, words, {}}));
}

TEST_CASE("wire: an event that waits for words it asked for is gone with its link, and those raised after the link is back are heard") {
    Rig r(true, freed_soon());
    const Id entity = r.wired<Said>(kMainMachine);
    const auto sent = [&] { return stats_to(r.pad.machine, r.pad_machine, kMainMachine).bytes_sent; };
    const auto missed = [&] { return undelivered(r.pad.machine, r.pad_machine, kMainMachine); };
    const Hash128 named = say(r.pw(), entity, 1, bytes(10 * kLong, 1));
    r.pw().payloads().pin(named, true);
    r.settled([&] { return r.main.said.size() == 1; });
    REQUIRE(r.forest.until([&] { return !r.w().payloads().has(named) && missed() == 0; }));
    const uint64_t before = sent();
    r.pw().emit(entity, Said{2, named});
    REQUIRE(r.forest.until([&] { return sent() > before + kLong / 5; }));
    r.relay->block(true);
    REQUIRE(missed() > 0);
    REQUIRE(r.main.said.size() == 1);
    REQUIRE(r.forest.until([&] { return missed() == 0; }));
    r.pw().emit(entity, Said{3, {}});
    r.settled([&] { return r.main.said.size() > 1; });
    CHECK(r.main.said == Numbers{1, 3});
}

TEST_CASE("wire: an event whose words are nowhere isn't heard on the other machine, and those after it are") {
    Rig r;
    const Id entity = r.wired<Said>(kMainMachine);
    r.pw().emit(entity, Said{1, Hash128{1, 2}});
    r.pw().emit(entity, Said{2, {}});
    r.settled([&] { return !r.main.said.empty() && r.main.said.back() == 2; });
    CHECK(r.main.said == Numbers{2});
}

TEST_CASE("wire: an event's words go from one iPad to another through the main node, which doesn't hear it") {
    Rig r;
    Wired other{joining("wires-other", dv::MachineKind::IPad, r.main.machine)};
    r.forest.machines.push_back(&other.machine);
    const Id entity = r.wired<Said>(join(r.forest, other.machine));
    const Bytes words = bytes(kLong, 1);
    say(r.pw(), entity, 1, words);
    r.settled([&] { return !other.said.empty(); });
    CHECK(other.said == Numbers{1});
    CHECK((other.words == std::vector<Bytes>{words}));
    CHECK(r.main.said.empty());
}

} // namespace
} // namespace quic_test
