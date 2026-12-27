// Events between machines over explicit wires, on real stacks: two or three worlds with the library, stepped in turn.
#include <cstdint>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "wires_rig.hpp"

namespace wires_test {
// As agent code defines a type: without DV_FIELDS, its layout known from the compiler alone.
struct Score {
    int32_t points = 0;
};
} // namespace wires_test

namespace quic_test {
namespace {

using dv::input::Input;
using dv::input::Kind;
using dv::input::Phase;
using wires_test::Score;

TEST_CASE("wire: a tap on a wired entity is heard once on the iPad and once on the main node") {
    Rig r;
    const Id button = r.wired<Tap>(kMainMachine);
    std::vector<Tap> arrived;
    r.w().on<Tap>([&](World&, Id, const Tap& tap) { arrived.push_back(tap); });
    r.pw().emit(button, Tap{7, r.pad_machine, {12, 34}});
    r.settled([&] { return !r.main.taps.empty(); });
    CHECK(r.pad.taps == std::vector<Id>{button});
    CHECK(r.main.taps == std::vector<Id>{button});
    REQUIRE(arrived.size() == 1);
    CHECK(arrived[0].step == 7);
    CHECK(arrived[0].viewer == r.pad_machine);
    CHECK(arrived[0].at.x == 12);
    CHECK(arrived[0].at.y == 34);
}

TEST_CASE("wire: a tap on an entity without a wire, or wired for another kind of event, is heard only on the iPad") {
    Rig r;
    const Id button = r.wired<Tap>(kMainMachine);
    const Id plain = r.w().create(dv::machines::board_of(r.w(), r.pad_machine));
    const Id other = r.wired<Ping>(kMainMachine);
    REQUIRE(r.pw().alive(plain));
    for (Id id : {plain, other, button}) r.pw().emit(id, Tap{});
    r.settled([&] { return !r.main.taps.empty(); });
    CHECK(r.pad.taps == std::vector<Id>{plain, other, button});
    CHECK(r.main.taps == std::vector<Id>{button});
}

TEST_CASE("wire: an event raised on the main node is heard once there and once on the iPad its entity is wired to") {
    Rig r;
    const Id entity = r.wired<Ping>(r.pad_machine);
    r.w().emit(entity, Ping{1});
    r.settled([&] { return !r.pad.pings.empty(); });
    CHECK(r.main.pings == std::vector<uint32_t>{1});
    CHECK(r.pad.pings == std::vector<uint32_t>{1});
}

TEST_CASE("wire: an event goes from one iPad to another through the main node, which does not hear it") {
    Rig r;
    Wired other{joining("wires-other", dv::MachineKind::IPad, r.main.machine)};
    r.forest.machines.push_back(&other.machine);
    const Id button = r.wired<Tap>(join(r.forest, other.machine));
    r.pw().emit(button, Tap{});
    r.settled([&] { return !other.taps.empty(); });
    CHECK(r.pad.taps == std::vector<Id>{button});
    CHECK(other.taps == std::vector<Id>{button});
    CHECK(r.main.taps.empty());
}

TEST_CASE("wire: an iPad adds a wire to an entity and takes it off again as well as the main node") {
    Rig r;
    const Id button = r.w().create(dv::machines::board_of(r.w(), r.pad_machine));
    const Id other = r.wired<Ping>(kMainMachine);
    REQUIRE(r.pw().alive(button));
    r.pw().set(button, SendTo<Tap>{kMainMachine});
    REQUIRE(r.forest.until([&] { return r.w().has<SendTo<Tap>>(button); }));
    r.pw().emit(button, Tap{});
    r.settled([&] { return !r.main.taps.empty(); });
    r.pw().remove<SendTo<Tap>>(button);
    r.pw().emit(button, Tap{});
    r.pw().emit(other, Ping{1});
    r.settled([&] { return !r.main.pings.empty(); });
    CHECK(r.pad.taps == std::vector<Id>{button, button});
    CHECK(r.main.taps == std::vector<Id>{button});
}

TEST_CASE("wire: a tap on its way does nothing once the main node has deleted its entity or taken the wire off it") {
    Rig r;
    const Id deleted = r.wired<Tap>(kMainMachine);
    const Id unwired = r.wired<Tap>(kMainMachine);
    const Id button = r.wired<Tap>(kMainMachine);
    for (Id id : {deleted, unwired, button}) r.pw().emit(id, Tap{});
    r.pw().step();
    r.w().destroy(deleted);
    r.w().remove<SendTo<Tap>>(unwired);
    r.settled([&] { return !r.main.taps.empty(); });
    CHECK(r.pad.taps == std::vector<Id>{deleted, unwired, button});
    CHECK(r.main.taps == std::vector<Id>{button});
}

TEST_CASE("wire: an event raised while the link is down does nothing on the main node, also when the link is back") {
    Rig r;
    const Id entity = r.wired<Ping>(kMainMachine);
    r.pad.machine.stack->pause();
    REQUIRE(r.forest.until([&] { return !up(r.pw(), r.pad_machine, kMainMachine); }));
    r.pw().emit(entity, Ping{1});
    r.forest.run(5);
    r.pad.machine.stack->unpause();
    REQUIRE(r.forest.until([&] { return up(r.pw(), r.pad_machine, kMainMachine) && up(r.w(), kMainMachine, r.pad_machine); }));
    r.forest.run(kSettle);
    r.pw().emit(entity, Ping{2});
    r.settled([&] { return !r.main.pings.empty(); });
    CHECK(r.pad.pings == std::vector<uint32_t>{1, 2});
    CHECK(r.main.pings == std::vector<uint32_t>{2});
}

TEST_CASE("wire: taps made before the iPad notices that its link is gone do nothing, also when the link is back") {
    Rig r(true);
    const Id entity = r.wired<Ping>(kMainMachine);
    const auto missed = [&] { return undelivered(r.pad.machine, r.pad_machine, kMainMachine); };
    r.relay->block(true);
    r.pw().emit(entity, Ping{1});
    r.pw().step();
    REQUIRE(missed() > 0);
    // After its idle timeout the iPad connects again, at the main node's own address and not through the relay.
    REQUIRE(r.forest.until([&] { return missed() == 0; }));
    r.pw().emit(entity, Ping{2});
    r.settled([&] { return !r.main.pings.empty(); });
    CHECK(r.pad.pings == std::vector<uint32_t>{1, 2});
    CHECK(r.main.pings == std::vector<uint32_t>{2});
}

TEST_CASE("wire: events raised for an iPad that is gone do nothing once it is back, though it connects again before the main node notices") {
    Rig r(true);
    const Id entity = r.wired<Ping>(r.pad_machine);
    const auto missed = [&] { return undelivered(r.main.machine, kMainMachine, r.pad_machine); };
    r.relay->block(true);
    // Some are sent, the network's queue fills, and the rest wait for it.
    for (uint32_t number = 1; number <= 5000; ++number) r.w().emit(entity, Ping{number});
    r.w().step();
    REQUIRE(missed() == limits().events.records_per_link);
    r.pad.machine.stack->pause();
    r.pad.machine.stack->unpause();
    REQUIRE(r.forest.until([&] { return missed() == 0; }));
    r.w().emit(entity, Ping{5001});
    r.settled([&] { return !r.pad.pings.empty(); });
    CHECK(r.pad.pings.size() == 1);
    CHECK(r.pad.pings.front() == 5001);
}

// A machine's network that takes every record and has read none of them yet, on connections the test counts.
struct Unread final : Stack, Links {
    IntentResult apply(const LinkIntent&) override { return IntentResult::Accepted; }
    std::size_t poll_status(std::span<LinkStatus>) override { return 0; }
    SendResult send(LinkId, std::span<const Record> records) override {
        for (const Record& record : records) taken.push_back(record.source);
        return {};
    }
    ReceiveResult receive(LinkId, std::span<RecordFragment>) override { return {}; }
    Stack& stack() override { return *this; }
    const QueueLimits& limits() const override { return queues; }
    Id machine() const override { return Id(1, 1); }
    LinkId link_of(Id) const override { return main_link(); }
    LinkId main_link() const override { return 1; }
    LinkEpoch epoch(LinkId) const override { return connected ? 1 : 0; }
    std::uint64_t connection(LinkId) const override { return connected; }
    void handle(TrafficKind, Handler) override {}

    QueueLimits queues = quic_test::limits();
    std::uint64_t connected = 1;
    std::vector<RecordSourceHandle> taken;
};

TEST_CASE("wire: an event the network hasn't read when its link goes can't be sent later, also when the link was away only between two steps") {
    const std::unique_ptr<World> w = test_world(1);
    dv::register_framework(*w);
    Unread network;
    dv::wires::Wires wires(*w, network);
    const Id entity = w->create();
    w->set(entity, SendTo<Ping>{kMainMachine});
    for (const std::uint64_t next : {std::uint64_t(0), std::uint64_t(2)}) {
        CAPTURE(next);
        network.connected = 1;
        network.taken.clear();
        w->emit(entity, Ping{1});
        w->step();
        REQUIRE(network.taken.size() == 1);
        network.connected = next;
        w->step();
        CHECK(!network.taken.front()->read_chunk(0, kUnit));
    }
}

TEST_CASE("wire: a link that went and came back between two steps is on another connection") {
    Rig r;
    const Network& network = *r.pad.machine.network;
    const std::uint64_t first = network.connection(network.main_link());
    CHECK(first != 0);
    r.pad.machine.stack->pause();
    r.pad.machine.stack->unpause();
    REQUIRE(wait_until([&] { return r.pad.machine.stack->link_stats(network.main_link())->connections == 2; }, kJoinMs));
    REQUIRE(r.forest.until([&] { return up(r.pw(), r.pad_machine, kMainMachine) && network.connection(network.main_link()) != 0; }));
    CHECK(network.connection(network.main_link()) != first);
}

TEST_CASE("wire: two machines with a direct connection send each other's events over it, and through the main node once it is gone") {
    Wired main{main_node("wires-main")};
    Wired x{joining("wires-x", dv::MachineKind::Node, main.machine)}, y{joining("wires-y", dv::MachineKind::Node, main.machine)};
    Forest forest{main.machine, {&x.machine, &y.machine}};
    const Id xe = join(forest, x.machine), ye = join(forest, y.machine);
    const Id entity = main.world().create(xe);
    main.world().set(entity, SendTo<Ping>{ye});
    const Id direct = dv::machines::connect(main.world(), xe, ye);
    REQUIRE(forest.until([&] { return x.world().has<SendTo<Ping>>(entity) && up(x.world(), xe, ye) && up(y.world(), ye, xe); }));
    // What reaches the main node now is lost there.
    main.world().enable_system("dv.receive_events", false);
    x.world().emit(entity, Ping{1});
    REQUIRE(forest.until([&] { return !y.pings.empty(); }));
    forest.run(kSettle);
    CHECK(y.pings == std::vector<uint32_t>{1});

    main.world().destroy(direct);
    REQUIRE(forest.until([&] { return !dv::machines::end_to(x.world(), xe, ye); }));
    x.world().emit(entity, Ping{2});
    forest.run(kSettle);
    CHECK(y.pings == std::vector<uint32_t>{1});
    main.world().enable_system("dv.receive_events", true);
    x.world().emit(entity, Ping{3});
    REQUIRE(forest.until([&] { return y.pings.size() > 1; }));
    forest.run(kSettle);
    CHECK(y.pings == std::vector<uint32_t>{1, 3});
    CHECK(main.pings.empty());
}

TEST_CASE("wire: 5,000 events of one step, more than a link's send queue holds, all arrive in the order they were raised") {
    Rig r;
    const Id entity = r.wired<Ping>(kMainMachine);
    std::vector<uint32_t> raised(5000);
    REQUIRE(raised.size() > limits().events.records_per_link);
    std::iota(raised.begin(), raised.end(), 0u);
    for (uint32_t number : raised) r.pw().emit(entity, Ping{number});
    r.settled([&] { return r.main.pings.size() >= raised.size(); });
    CHECK(r.main.pings == raised);
}

TEST_CASE("wire: a world without wires keeps none of the events it dispatches") {
    const std::unique_ptr<World> w = test_world(dv::kNodeDevice);
    w->emit(w->create(), Ping{1});
    w->dispatch();
    int kept = 0;
    w->step_events([&](const dv::RaisedEvent&) { ++kept; });
    CHECK(kept == 0);
}

TEST_CASE("wire: 1,000 events of one machine, over several steps, arrive in the order they were raised") {
    Rig r;
    const Id entity = r.wired<Ping>(kMainMachine);
    std::vector<uint32_t> raised(1000);
    std::iota(raised.begin(), raised.end(), 0u);
    for (uint32_t number : raised) {
        r.pw().emit(entity, Ping{number});
        if (number % 100 == 99) r.pw().step();
    }
    r.settled([&] { return r.main.pings.size() >= raised.size(); });
    CHECK(r.main.pings == raised);
}

// What the compiler of agent code reports for its types.
const dv::TypeDesc* score_layout(std::string_view cxx_name) {
    static const dv::TypeDesc score = [] {
        dv::TypeDesc d;
        d.name = "Score";
        d.size = sizeof(Score);
        d.align = alignof(Score);
        d.fields.push_back({"points", 0, sizeof(int32_t), 1, dv::Scalar::I32});
        return d;
    }();
    return cxx_name == dv::detail::cxx_name<Score>() ? &score : nullptr;
}

struct AgentTypes {
    AgentTypes() { dv::set_compiled_layouts(score_layout); }
    ~AgentTypes() { dv::set_compiled_layouts(nullptr); }
};

TEST_CASE("wire: an event of a type agent code defined while the board runs crosses like any other") {
    const AgentTypes types;
    Rig r;
    std::vector<int32_t> heard;
    r.w().on<Score>([&](World&, Id, const Score& score) { heard.push_back(score.points); });
    const Id entity = r.wired<Score>(kMainMachine);
    CHECK(r.w().store().find_type("dv::SendTo<Score>") != dv::kNoType);
    const dv::TypeId score = r.pw().store().find_type("Score");
    REQUIRE(score != dv::kNoType);
    const Score sent{42};
    r.pw().emit_raw(score, entity, &sent, sizeof(sent));
    r.settled([&] { return !heard.empty(); });
    CHECK(heard == std::vector<int32_t>{42});
}

TEST_CASE("wire: code switches either system off by name and what is raised meanwhile is lost, or puts its own in its place") {
    Rig r;
    const Id entity = r.wired<Ping>(kMainMachine);
    uint32_t number = 0;
    const std::vector<std::pair<World*, std::string>> systems{{&r.pw(), "dv.send_events"}, {&r.w(), "dv.receive_events"}};
    for (const auto& system : systems) {
        CAPTURE(system.second);
        r.main.pings.clear();
        system.first->enable_system(system.second, false);
        r.pw().emit(entity, Ping{++number});
        r.forest.run(kSettle);
        system.first->enable_system(system.second, true);
        r.pw().emit(entity, Ping{++number});
        r.settled([&] { return !r.main.pings.empty(); });
        CHECK(r.main.pings == std::vector<uint32_t>{number});
    }
    int sent = 0, received = 0;
    r.pw().replace_system("dv.send_events", [&](World&) {
        ++sent;
        r.pad.wires.send();
    });
    r.w().replace_system("dv.receive_events", [&](World&) {
        ++received;
        r.main.wires.receive();
    });
    r.main.pings.clear();
    r.pw().emit(entity, Ping{++number});
    r.settled([&] { return !r.main.pings.empty(); });
    CHECK(sent > 0);
    CHECK(received > 0);
    CHECK(r.main.pings == std::vector<uint32_t>{number});
}

TEST_CASE("wire: hover, stick and mouse positions that wait to be sent merge; Pencil and finger points all arrive") {
    Rig r;
    const Id entity = r.wired<Input>(kMainMachine);
    std::vector<Input> heard;
    r.w().on<Input>([&](World&, Id, const Input& in) { heard.push_back(in); });
    const auto emit_three = [&](Kind kind, Phase phase) {
        for (int i = 1; i <= 3; ++i) {
            Input in;
            in.kind = kind;
            in.phase = phase;
            in.at = {double(i), 0};
            in.delta = {1, 0};
            r.pw().emit(entity, in);
        }
    };
    emit_three(Kind::Pointer, Phase::Hover);
    emit_three(Kind::Axis, Phase::Move);
    emit_three(Kind::Motion, Phase::Move);
    emit_three(Kind::Pointer, Phase::Move);
    r.settled([&] { return heard.size() >= 6; });
    REQUIRE(heard.size() == 6);
    CHECK(heard[0].phase == Phase::Hover);
    CHECK(heard[0].at.x == 3);
    CHECK(heard[1].kind == Kind::Axis);
    CHECK(heard[1].at.x == 3);
    CHECK(heard[2].kind == Kind::Motion);
    CHECK(heard[2].delta.x == 3);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(heard[3 + i].kind == Kind::Pointer);
        CHECK(heard[3 + i].at.x == double(i + 1));
    }
}

TEST_CASE("wire: a wire is saved with its entity") {
    ScratchDir dir;
    const std::string folder = dir.path + "/board";
    const Id machine(7, 1);
    Id button;
    {
        std::unique_ptr<World> w = test_world(dv::kNodeDevice);
        dv::board::Library library(*w);
        const Id root = library.open();
        dv::save::Saver saver(*w, folder, 0xB0A2D);
        button = w->create(root);
        w->set(button, SendTo<Tap>{machine});
        w->step();
    }
    dv::save::Loaded loaded = dv::save::load(folder, [] { return test_world(dv::kNodeDevice); });
    REQUIRE_MESSAGE(loaded.error.empty(), loaded.error);
    const SendTo<Tap>* wire = loaded.world->get<SendTo<Tap>>(button);
    REQUIRE(wire);
    CHECK(wire->machine == machine);
}

} // namespace
} // namespace quic_test
