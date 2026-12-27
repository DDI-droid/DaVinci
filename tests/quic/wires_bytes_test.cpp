// Events that name large bytes by hash, such as the words of a message, between machines on real stacks.
#include <chrono>
#include <cstdint>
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
