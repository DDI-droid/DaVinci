// Whom the main node lets in, over real QUIC: a device on its list, or one that shows the code that waits.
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

const std::string kRight = "000102030405060708090a0b0c0d0e0f", kWrong = "000102030405060708090a0b0c0d0e0e";
constexpr LinkId kLink = 1;

// A main node's list, kept in memory; kRight is the code that waits.
class List final : public PairedDevices {
public:
    bool has(const std::string& key) const override {
        const std::lock_guard<std::mutex> guard(lock_);
        return keys_.count(key) != 0;
    }
    bool expects_one() const override {
        const std::lock_guard<std::mutex> guard(lock_);
        return waiting_;
    }
    void refresh() override {}
    PairResult pair(const std::string& key, dv::MachineKind, const PairingCode& code) override {
        const std::lock_guard<std::mutex> guard(lock_);
        for (size_t i = 0; i < code.size(); ++i)
            if (code[i] != i) return PairResult::Refused;
        if (!waiting_) return PairResult::Refused;
        ++asked_;
        if (saving_ != PairResult::Paired) return saving_;
        waiting_ = false;
        keys_.insert(key);
        return PairResult::Paired;
    }
    // What saving the list comes to: still going on, failed or done.
    void saving(PairResult result) {
        const std::lock_guard<std::mutex> guard(lock_);
        saving_ = result;
    }
    // How often a device with the right code has asked.
    int asked() const {
        const std::lock_guard<std::mutex> guard(lock_);
        return asked_;
    }
    void expect_one(bool on) {
        const std::lock_guard<std::mutex> guard(lock_);
        waiting_ = on;
    }
    void put(const std::string& key) {
        const std::lock_guard<std::mutex> guard(lock_);
        keys_.insert(key);
    }
    void take_off(const std::string& key) {
        const std::lock_guard<std::mutex> guard(lock_);
        keys_.erase(key);
    }

private:
    mutable std::mutex lock_;
    std::set<std::string> keys_;
    bool waiting_ = false;
    PairResult saving_ = PairResult::Paired;
    int asked_ = 0;
};

Machine main_with(List& list) {
    NetworkConfig network;
    network.main = true;
    network.commit = "main-commit";
    network.paired = &list;
    return start("pair-main", network, Start{.tune = [&list](QuicConfig& config) { config.accept_peer = Network::peer_hook(list); }});
}

Machine pad_with(const std::string& code, const Machine& main) {
    NetworkConfig network;
    network.kind = dv::MachineKind::IPad;
    network.commit = "pad-commit";
    network.main_endpoint = address_of(*main.stack) + "#" + main.stack->key();
    network.code = code;
    return start("pair-pad", network, Start{});
}

// How often the machine's link to the main node has come up.
std::uint64_t dials(const Machine& m, const Machine& main) {
    const auto stats = m.stack->link_stats(QuicStack::reach_link(main.stack->key(), true));
    return stats ? stats->connections : 0;
}

// Whether the main node has made an entity for the machine.
bool known(Machine& main, const Machine& m) { return bool(dv::machines::find(*main.world, std::span<const uint8_t, 32>(key_of(*m.stack)))); }

Record first_message(const std::string& code) {
    auto bytes = std::make_shared<std::vector<std::byte>>(kFirstMessageBytes);
    (*bytes)[0] = std::byte('M');
    (*bytes)[1] = std::byte(uint8_t(dv::MachineKind::IPad));
    for (size_t i = 0; i < sizeof(PairingCode); ++i) (*bytes)[bytes->size() - sizeof(PairingCode) + i] = std::byte(std::stoul(code.substr(2 * i, 2), nullptr, 16));
    const std::span<const std::byte> view(bytes->data(), bytes->size());
    Record record;
    record.traffic = TrafficKind::Event;
    record.source = std::make_shared<ResidentSource>(std::make_shared<const Buffer>(std::move(bytes), view));
    return record;
}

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

TEST_CASE("network: a device that shows the right code is let in, the code is spent, and the device needs none from then on") {
    List list;
    Machine main = main_with(list);
    list.expect_one(true);
    Machine pad = pad_with(kRight, main);
    Forest forest{main, {&pad}};
    const Id entity = join(forest, pad);
    CHECK(list.has(pad.stack->key()));
    CHECK_FALSE(list.expects_one());
    CHECK_FALSE(pad.network->not_paired());

    forest.machines.clear();
    pad.stop();
    Machine again = pad_with({}, main);
    forest.machines.push_back(&again);
    CHECK(join(forest, again) == entity);
}

TEST_CASE("network: a device with a wrong code or none is told that it isn't paired and gets nothing: no entity, no board, no tree; the code goes on waiting") {
    for (const std::string& code : {kWrong, std::string()}) {
        CAPTURE(code);
        List list;
        Machine main = main_with(list);
        int arrived = 0;
        main.world->on<dv::MachineArrived>("test.arrived", [&](World&, Id, const dv::MachineArrived&) { ++arrived; });
        list.expect_one(true);
        Machine pad = pad_with(code, main);
        Forest forest{main, {&pad}};
        CHECK(forest.until([&] { return pad.network->not_paired(); }));
        // It dials again, and it is no different.
        CHECK(forest.until([&] { return dials(pad, main) >= 2; }));
        CHECK(arrived == 0);
        CHECK_FALSE(known(main, pad));
        CHECK(!pad.network->machine());
        CHECK(pad.sync->board() == 0);
        CHECK(pad.sync->run() == 0);
        CHECK_FALSE(list.has(pad.stack->key()));
        CHECK(list.expects_one());
    }
}

TEST_CASE("network: while no code waits the main node refuses a device's key, whatever code it has, and the device is told the same") {
    List list;
    Machine main = main_with(list);
    Machine pad = pad_with(kRight, main);
    Forest forest{main, {&pad}};
    CHECK(forest.until([&] { return pad.network->not_paired(); }));
    CHECK_FALSE(known(main, pad));
    CHECK(!main.stack->link_stats(QuicStack::reach_link(pad.stack->key(), false)));
    // Once a code waits, the one it has is the right one.
    list.expect_one(true);
    join(forest, pad);
    CHECK_FALSE(pad.network->not_paired());
}

TEST_CASE("network: a device taken off the list loses its link within a second and is told; it gets nothing more of its own tree, even while a code waits, until it is on the list again") {
    List list;
    Machine main = main_with(list);
    list.expect_one(true);
    Machine pad = pad_with(kRight, main);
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

    list.expect_one(true);
    const std::uint64_t before = dials(pad, main);
    CHECK(forest.until([&] { return dials(pad, main) >= before + 2; }));
    CHECK(list.expects_one());
    CHECK_FALSE(pad.world->alive(later));
    CHECK(state_of(*main.world, kMainMachine, entity)->status == dv::ConnectionStatus::Failed);
    CHECK(std::string(state_of(*main.world, kMainMachine, entity)->reason) == "the device is not paired");

    list.put(pad.stack->key());
    CHECK(forest.until([&] { return pad.world->alive(later) && up(*main.world, kMainMachine, entity); }));
}

TEST_CASE("network: a device taken off the list just as its addresses change loses its link all the same") {
    List list;
    Machine main = main_with(list);
    list.expect_one(true);
    Machine pad = pad_with(kRight, main);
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
    list.expect_one(true);
    Machine pad = pad_with(kRight, main);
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
    Machine pad = pad_with({}, main);
    Machine node = joining("pair-node", dv::MachineKind::Node, main);
    list.put(pad.stack->key());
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

TEST_CASE("network: what a device sends ahead of its first message waits until its code proves right, and is dropped when it is wrong") {
    for (const bool right : {true, false}) {
        CAPTURE(right);
        List list;
        Machine main = main_with(list);
        std::vector<size_t> got;
        main.network->handle(TrafficKind::Stream, [&](Arrival&& arrival) { got.push_back(arrival.bytes.size()); });
        list.expect_one(true);
        Raw device("pair-raw", main);
        REQUIRE(device.until([&] { return device.side.ups >= 1; }));
        REQUIRE(device.send(data_record(1, 1, 100)));
        for (int i = 0; i < 200; ++i) device.step();
        CHECK(got.empty());

        REQUIRE(device.send(first_message(right ? kRight : kWrong)));
        CHECK(device.until([&] { return right ? !got.empty() : device.side.last_error == LinkError::KeyProofFailed; }));
        CHECK(got == (right ? std::vector<size_t>{100} : std::vector<size_t>{}));
    }
}

TEST_CASE("network: a device with the right code gets in once its key is saved, with all it has sent by then, and is turned away when that fails") {
    for (const bool saved : {true, false}) {
        CAPTURE(saved);
        List list;
        Machine main = main_with(list);
        std::vector<size_t> got;
        main.network->handle(TrafficKind::Stream, [&](Arrival&& arrival) { got.push_back(arrival.bytes.size()); });
        list.expect_one(true);
        list.saving(PairResult::Saving);
        Raw device("pair-raw", main);
        REQUIRE(device.until([&] { return device.side.ups >= 1; }));
        REQUIRE(device.send(first_message(kRight)));
        REQUIRE(device.until([&] { return list.asked() > 0; }));
        // More, and larger, than a stranger may send.
        const std::vector<size_t> sent(12, 2000);
        for (const size_t size : sent) REQUIRE(device.send(data_record(1, 1, size)));
        for (int i = 0; i < 200; ++i) device.step();
        CHECK(got.empty());
        CHECK_FALSE(dv::machines::find(*main.world, std::span<const uint8_t, 32>(key_of(device.stack))));
        CHECK(device.side.downs == 0);

        list.saving(saved ? PairResult::Paired : PairResult::Refused);
        CHECK(device.until([&] { return saved ? got.size() == sent.size() : device.side.last_error == LinkError::KeyProofFailed; }));
        CHECK(got == (saved ? sent : std::vector<size_t>{}));
    }
}

TEST_CASE("network: a device taken off the list, also while it was away, gets no record when it connects while a code waits and says nothing") {
    for (const bool away : {false, true}) {
        CAPTURE(away);
        List list;
        Machine main = main_with(list);
        list.expect_one(true);
        Machine pad = pad_with(kRight, main);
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

        list.expect_one(true);
        Raw same("pair-pad", main);
        REQUIRE(same.stack.key() == key);
        REQUIRE(same.until([&] { return same.side.ups >= 1; }));
        for (int i = 0; i < 300; ++i) {
            main.world->create(entity);
            same.step();
        }
        CHECK(same.side.sink.done.empty());
        CHECK(same.side.sink.channel_bytes.empty());
    }
}

TEST_CASE("network: a device that was taken off gets in with its new code every time, though it steps sixty times a second and its tree is changing") {
    List list;
    Machine main = main_with(list);
    list.expect_one(true);
    Machine pad = pad_with(kRight, main);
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
        list.expect_one(true);
        pad = pad_with(kRight, main);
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

TEST_CASE("network: a record whose header claims more than any memory costs the main node nothing: sent before a code it turns the device away, and the right device still gets in") {
    List list;
    Machine main = main_with(list);
    list.expect_one(true);
    Raw device("pair-raw", main);
    REQUIRE(device.until([&] { return device.side.ups >= 1; }));
    REQUIRE(device.send(data_record(1, 1, wire::kMaxVarint)));
    REQUIRE_NOTHROW(device.until([&] { return device.side.last_error == LinkError::KeyProofFailed; }));
    CHECK(device.side.last_error == LinkError::KeyProofFailed);
    CHECK(list.expects_one());
    Machine pad = pad_with(kRight, main);
    Forest forest{main, {&pad}};
    join(forest, pad);

    // Paired, it stays connected, and only what has arrived takes memory.
    list.put(device.stack.key());
    const int ups = device.side.ups;
    REQUIRE(device.until([&] { return device.side.ups > ups; }));
    const int downs = device.side.downs;
    REQUIRE(device.send(data_record(1, 1, wire::kMaxVarint)));
    for (int i = 0; i < 50; ++i) REQUIRE_NOTHROW(device.step());
    CHECK(device.side.downs == downs);
}

} // namespace quic_test
