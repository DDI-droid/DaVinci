// Whom a main node's board lets in, over real QUIC: the devices on its list.
#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/net/sources.hpp"
#include "davinci/net/wire.hpp"
#include "forest.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::kMainMachine;
using dv::World;

constexpr LinkId kLink = 1;

// A main node's list, kept in memory, and what another program has changed in its file since it was read.
class List final : public PairedDevices {
public:
    bool has(const std::string& key) const override {
        const std::lock_guard<std::mutex> guard(lock_);
        return keys_.count(key) != 0;
    }
    bool read_now() override {
        const std::lock_guard<std::mutex> guard(lock_);
        keys_ = file_;
        return true;
    }
    void refresh() override {}
    void put(const std::string& key) {
        put_in_file(key);
        read_now();
    }
    void put_in_file(const std::string& key) {
        const std::lock_guard<std::mutex> guard(lock_);
        file_.insert(key);
    }
    void take_off(const std::string& key) {
        const std::lock_guard<std::mutex> guard(lock_);
        file_.erase(key);
        keys_ = file_;
    }

private:
    mutable std::mutex lock_;
    std::set<std::string> keys_, file_;
};

Machine main_with(List& list) {
    NetworkConfig network;
    network.main = true;
    network.commit = "main-commit";
    network.paired = &list;
    return start("pair-main", network, Start{.tune = [&list](QuicConfig& config) { config.accept_peer = Network::peer_hook(list); }});
}

Machine pad_for(const Machine& main) {
    NetworkConfig network;
    network.kind = dv::MachineKind::IPad;
    network.commit = "pad-commit";
    network.main_endpoint = address_of(*main.stack) + "#" + main.stack->key();
    return start("pair-pad", network, Start{});
}

// The same, paired.
Machine listed_pad(List& list, const Machine& main) {
    Machine pad = pad_for(main);
    list.put(pad.stack->key());
    return pad;
}

// Whether the main node has made an entity for the machine.
bool known(Machine& main, const Machine& m) { return bool(dv::machines::find(*main.world, std::span<const uint8_t, 32>(key_of(*m.stack)))); }

// A device that is only a stack, so it sends just what a test makes it send, and drops nothing it gets.
struct Raw {
    Raw(const std::string& name, Machine& to, const Tune& tune = {}) : main(to), stack(config_of(name, tune)), side(stack, kLink) {
        REQUIRE(stack.error().empty());
        const std::vector<std::byte> endpoint = bytes_of(address_of(*main.stack) + "#" + main.stack->key());
        REQUIRE(stack.apply(LinkIntent{LinkIntentKind::Open, kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    }
    void step() {
        main.world->step();
        side.pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    template <class Done> bool until(Done&& done) {
        return wait_until(
            [&] {
                step();
                return done();
            },
            kJoinMs);
    }
    static QuicConfig config_of(const std::string& name, const Tune& tune) {
        QuicConfig config = make_config(make_identity(name));
        if (tune) tune(config);
        return config;
    }
    bool send(const Record& record) { return stack.send(kLink, std::span<const Record>(&record, 1)).accepted_records == 1; }

    Machine& main;
    QuicStack stack;
    Side side;
};

} // namespace

TEST_CASE("network: a device that isn't on the list is told that it isn't paired and gets nothing: no entity, no board, no tree; once it is on the list it gets in, at once") {
    List list;
    Machine main = main_with(list);
    int arrived = 0;
    main.world->on<dv::MachineArrived>("test.arrived", [&](World&, Id, const dv::MachineArrived&) { ++arrived; });
    Machine pad = pad_for(main);
    Forest forest{main, {&pad}};
    REQUIRE(forest.until([&] { return pad.network->not_paired(); }));
    CHECK(!main.stack->link_stats(QuicStack::reach_link(pad.stack->key(), false)));
    CHECK(arrived == 0);
    CHECK_FALSE(known(main, pad));
    CHECK(!pad.network->machine());
    CHECK(pad.sync->board() == 0);
    CHECK(pad.sync->run() == 0);

    // Its node process has just paired it, which this list hasn't read yet.
    list.put_in_file(pad.stack->key());
    const Id entity = join(forest, pad);
    CHECK(arrived >= 1);
    CHECK_FALSE(pad.network->not_paired());

    forest.machines.clear();
    pad.stop();
    Machine again = pad_for(main);
    forest.machines.push_back(&again);
    CHECK(join(forest, again) == entity);
}

TEST_CASE("network: a device taken off the list loses its link and is told; it gets nothing more of its own tree until it is on the list again") {
    List list;
    Machine main = main_with(list);
    Machine pad = listed_pad(list, main);
    Forest forest{main, {&pad}};
    const Id entity = join(forest, pad);

    list.take_off(pad.stack->key());
    REQUIRE(forest.until([&] { return pad.network->not_paired(); }));
    REQUIRE(state_of(*main.world, kMainMachine, entity));
    CHECK(state_of(*main.world, kMainMachine, entity)->status == dv::ConnectionStatus::Failed);
    CHECK(std::string(state_of(*main.world, kMainMachine, entity)->reason) == "the device is not paired");
    const Id later = main.world->create(entity);
    REQUIRE(later);
    forest.run(300);
    CHECK_FALSE(pad.world->alive(later));

    list.put(pad.stack->key());
    CHECK(forest.until([&] { return pad.world->alive(later) && up(*main.world, kMainMachine, entity); }));
    CHECK_FALSE(pad.network->not_paired());
}

TEST_CASE("network: a device taken off the list just as its addresses change loses its link all the same") {
    List list;
    Machine main = main_with(list);
    Machine pad = listed_pad(list, main);
    Forest forest{main, {&pad}};
    const Id entity = join(forest, pad), end = dv::machines::end_to(*main.world, kMainMachine, entity);
    dv::Connection moved = *main.world->get<dv::Connection>(end);
    moved.addresses[0] = dv::machines::parse("192.0.2.7:7700").value();
    moved.address_count = std::max<uint8_t>(moved.address_count, 1);
    main.world->set(end, moved);
    list.take_off(pad.stack->key());
    CHECK(forest.until([&] { return pad.network->not_paired(); }));
}

TEST_CASE("network: a device that broke the protocol before it was taken off the list loses its link like any other") {
    List list;
    Machine main = main_with(list);
    Machine pad = listed_pad(list, main);
    Forest forest{main, {&pad}};
    const Id entity = join(forest, pad);
    const std::string key = pad.stack->key();
    forest.machines.clear();
    pad.stop();
    REQUIRE(forest.until([&] { return !up(*main.world, kMainMachine, entity); }));

    // It announces more channels than the main node keeps room for.
    Raw broken("pair-pad", main, [](QuicConfig& config) { config.limits.data.channels_per_kind *= 2; });
    const LinkId link = QuicStack::reach_link(key, false);
    REQUIRE(broken.until([&] {
        const auto stats = main.stack->link_stats(link);
        return stats && !stats->last_violation.empty() && state_of(*main.world, kMainMachine, entity)->status == dv::ConnectionStatus::Failed;
    }));
    list.take_off(key);
    CHECK(broken.until([&] { return !main.stack->link_stats(link); }));
    CHECK(broken.until([&] { return std::string(state_of(*main.world, kMainMachine, entity)->reason) == "the device is not paired"; }));
}

TEST_CASE("network: a device taken off the list loses its direct connections too, and gets no other while it is off it") {
    List list;
    Machine main = main_with(list);
    Machine pad = listed_pad(list, main);
    Machine node = joining("pair-node", dv::MachineKind::Node, main);
    list.put(node.stack->key());
    Forest forest{main, {&pad, &node}};
    const Id pad_entity = join(forest, pad), node_entity = join(forest, node);
    REQUIRE(dv::machines::connect(*main.world, pad_entity, node_entity));
    REQUIRE(forest.until([&] { return up(*node.world, node_entity, pad_entity) && up(*pad.world, pad_entity, node_entity); }));
    const LinkId direct = node.network->link_of(dv::machines::end_to(*node.world, node_entity, pad_entity));

    list.take_off(pad.stack->key());
    CHECK(forest.until([&] { return !node.stack->link_stats(direct); }));
    CHECK_FALSE(dv::machines::end_to(*main.world, node_entity, pad_entity));
    CHECK_FALSE(dv::machines::end_to(*main.world, pad_entity, node_entity));
    CHECK(up(*node.world, node_entity, kMainMachine));

    dv::machines::connect(*main.world, pad_entity, node_entity);
    CHECK(forest.until([&] { return !dv::machines::end_to(*main.world, node_entity, pad_entity); }));
    forest.run(300);
    CHECK_FALSE(node.stack->link_stats(direct));
}

TEST_CASE("network: a machine makes room at once for the whole of a large record from its main node") {
    Machine main = main_node("room-main");
    Machine pad = joining("room-pad", dv::MachineKind::IPad, main);
    Forest forest{main, {&pad}};
    const Id entity = join(forest, pad);
    std::vector<std::byte> arrived;
    pad.network->handle(TrafficKind::Stream, [&](Arrival&& arrival) { arrived = std::move(arrival.bytes); });
    constexpr std::uint64_t kSize = (std::uint64_t(3) << 20) + 1;
    const Record large = data_record(1, 1, kSize);
    const LinkId link = main.network->link_of(dv::machines::end_to(*main.world, kMainMachine, entity));
    REQUIRE(main.stack->send(link, std::span<const Record>(&large, 1)).accepted_records == 1);
    REQUIRE(forest.until([&] { return !arrived.empty(); }));
    CHECK(arrived.size() == kSize);
    CHECK(arrived.capacity() == kSize);
}

TEST_CASE("network: a device taken off the list, also while it was away, gets no record when it connects") {
    for (const bool away : {false, true}) {
        CAPTURE(away);
        List list;
        Machine main = main_with(list);
        Machine pad = listed_pad(list, main);
        Forest forest{main, {&pad}};
        const Id entity = join(forest, pad);
        const std::string key = pad.stack->key();
        // What it says of itself has arrived, so from here on only the list changes.
        forest.run(200);
        const auto leave = [&] {
            forest.machines.clear();
            pad.stop();
            REQUIRE(forest.until([&] { return !up(*main.world, kMainMachine, entity); }));
        };
        if (away) leave();
        list.take_off(key);
        CHECK(forest.until([&] { return !main.stack->link_stats(QuicStack::reach_link(key, false)); }));
        if (!away) leave();

        Raw same("pair-pad", main);
        REQUIRE(same.stack.key() == key);
        REQUIRE(same.until([&] {
            main.world->create(entity);
            return same.side.last_error == LinkError::KeyProofFailed;
        }));
        CHECK(same.side.sink.done.empty());
        CHECK(same.side.sink.channel_bytes.empty());
    }
}

TEST_CASE("network: a device that was taken off gets in every time it is paired again, though it steps sixty times a second and its tree is changing") {
    List list;
    Machine main = main_with(list);
    Machine pad = listed_pad(list, main);
    Forest forest{main, {&pad}};
    const Id entity = join(forest, pad);
    const std::string key = pad.stack->key();
    forest.machines.clear();
    Id changing;
    for (int round = 0; round < 50; ++round) {
        CAPTURE(round);
        pad.stop();
        REQUIRE(forest.until([&] { return !up(*main.world, kMainMachine, entity); }));
        list.take_off(key);
        forest.run(1);
        list.put_in_file(key);
        pad = pad_for(main);
        auto next = std::chrono::steady_clock::now();
        REQUIRE(forest.until([&] {
            if (changing) main.world->destroy(changing);
            changing = main.world->create(entity);
            if (std::chrono::steady_clock::now() < next) return false;
            next += std::chrono::microseconds(16667);
            pad.world->step();
            return pad.sync->joined();
        }));
    }
}

TEST_CASE("network: a record whose header claims more than any memory costs the main node nothing: only what has arrived of it takes memory") {
    List list;
    Machine main = main_with(list);
    Raw device("pair-raw", main);
    list.put(device.stack.key());
    REQUIRE(device.until([&] { return device.side.ups >= 1; }));
    const int downs = device.side.downs;
    REQUIRE(device.send(data_record(1, 1, wire::kMaxVarint)));
    for (int i = 0; i < 50; ++i) REQUIRE_NOTHROW(device.step());
    CHECK(device.side.downs == downs);
}

} // namespace quic_test
