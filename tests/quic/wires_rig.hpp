#pragma once
// What the tests of events between machines share: a machine with its library, its wires and what it heard, and the main node with one iPad or two machines joined.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/payloads.hpp"
#include "forest.hpp"

namespace wires_test {
// Which of many events of one kind this is.
struct Ping {
    uint32_t number = 0;
};
// What one machine tells another, its words as long as they need to be.
struct Said {
    uint64_t number = 0;
    dv::Hash128 words;
};
} // namespace wires_test

DV_FIELDS(wires_test::Ping, number)
DV_FIELDS(wires_test::Said, number, words)

namespace quic_test {

using dv::Id;
using dv::kMainMachine;
using dv::SendTo;
using dv::World;
using dv::input::Tap;
using wires_test::Ping;
using wires_test::Said;
using Bytes = std::vector<std::byte>;

// Steps after the last event a test waits for, in which one too many would arrive.
constexpr int kSettle = int(30 * kSlowdown);

// A machine with the library and its wires, and the events its world heard.
struct Wired {
    explicit Wired(Machine started) : machine(std::move(started)) {
        library.open();
        world().on<Tap>([this](World&, Id id, const Tap&) { taps.push_back(id); });
        world().on<Ping>([this](World&, Id, const Ping& ping) { pings.push_back(ping.number); });
        world().on<Said>([this](World& w, Id, const Said& what) {
            const dv::PayloadBytes* found = w.payloads().get(what.words);
            said.push_back(what.number);
            words.push_back(found ? Bytes(found->begin(), found->end()) : Bytes{});
        });
    }
    World& world() { return *machine.world; }

    Machine machine;
    dv::board::Library library{*machine.world};
    dv::wires::Wires wires{*machine.world, *machine.network};
    std::vector<Id> taps;
    std::vector<uint32_t> pings;
    std::vector<uint64_t> said;
    // The words of each, as an observer could read them just then.
    std::vector<Bytes> words;
};

// An iPad behind the relay, whose connection ends when it has heard nothing for a while.
inline Start behind(const UdpRelay& relay) {
    Start start;
    start.main_address = relay.address();
    start.tune = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    return start;
}

inline Start timed(Start start, const dv::sync::Timing& timing) {
    start.sync.timing = timing;
    return start;
}

// What a machine's network says of its link to the peer.
inline QuicLinkStats stats_to(const Machine& m, Id machine, Id peer) {
    const auto stats = m.stack->link_stats(m.network->link_of(dv::machines::end_to(*m.world, machine, peer)));
    REQUIRE(stats);
    return *stats;
}

// From here on a world sends no state between this machine and the main node, while events go as ever; until it does again.
inline void hold_state(World& w, Id machine) { w.set(machine, dv::SyncRate{0.01f}); }
inline void send_state(World& w, Id machine) { w.remove<dv::SyncRate>(machine); }

// Without the main node's hash checks, which would bring over what hold_state holds back.
inline dv::sync::Timing unchecked() {
    dv::sync::Timing timing;
    timing.summary_every = 1000000;
    return timing;
}

// The events a machine's network still holds for its peer, sent or not.
inline uint64_t undelivered(const Machine& m, Id machine, Id peer) {
    const QuicLinkStats stats = stats_to(m, machine, peer);
    return stats.held_records - stats.held_data_records;
}

// The main node and one iPad, which joins through a relay when the test makes their link go silent.
struct Rig {
    explicit Rig(bool relayed = false, const dv::sync::Timing& timing = {})
        : main(main_node("wires-main", timed({}, timing))), relay(relayed ? std::make_unique<UdpRelay>(address_of(*main.machine.stack)) : nullptr),
          pad(joining("wires-pad", dv::MachineKind::IPad, main.machine, timed(relay ? behind(*relay) : Start{}, timing))) {}

    Wired main;
    std::unique_ptr<UdpRelay> relay;
    Wired pad;
    Forest forest{main.machine, {&pad.machine}};
    Id pad_machine = join(forest, pad.machine);

    World& w() { return main.world(); }
    World& pw() { return pad.world(); }
    // An entity on the iPad's board whose events of type E also go to that machine, once the iPad has its wire.
    template <class E> Id wired(Id machine) {
        const Id id = w().create(dv::machines::board_of(w(), pad_machine));
        w().set(id, SendTo<E>{machine});
        REQUIRE(forest.until([&] { return pw().has<SendTo<E>>(id); }));
        return id;
    }
    template <class Predicate> void settled(Predicate&& done) {
        REQUIRE(forest.until(done));
        forest.run(kSettle);
    }
};

// The main node and two machines, with a direct connection between those.
struct DirectRig {
    DirectRig() {
        REQUIRE(forest.until([&] { return up(x.world(), xe, ye) && up(y.world(), ye, xe); }));
    }

    Wired main{main_node("wires-main")};
    Wired x{joining("wires-x", dv::MachineKind::Node, main.machine)}, y{joining("wires-y", dv::MachineKind::Node, main.machine)};
    Forest forest{main.machine, {&x.machine, &y.machine}};
    Id xe = join(forest, x.machine), ye = join(forest, y.machine);
    Id direct = dv::machines::connect(main.world(), xe, ye);

    // An entity in the first machine's tree whose events of type E also go to the second, once the first has its wire.
    template <class E> Id wired(Wired& from, Id tree, Id to) {
        const Id id = main.world().create(tree);
        main.world().set(id, SendTo<E>{to});
        REQUIRE(forest.until([&] { return from.world().has<SendTo<E>>(id); }));
        return id;
    }
};

} // namespace quic_test
