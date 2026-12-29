// The systems of a machine's tree over real stacks: the main node puts them there, sync carries them, and they run on that machine, over that tree only.
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/save.hpp"
#include "forest.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::World;
using dv::tree_systems::davincis;
using Names = std::vector<std::string>;

constexpr const char* kLifetime = "dv.lifetime";
constexpr const char* kDerive = "dv.derive";
constexpr const char* kClock = "dv.video.clock";

bool runs(World& w, const std::string& name) { return w.has_system(name) || w.has_observer(name); }

// Those of the names that run in the world.
Names running(World& w, const Names& names) {
    Names out;
    for (const std::string& name : names)
        if (runs(w, name)) out.push_back(name);
    return out;
}

// A machine as its program opens it, with DaVinci's library and its streams.
struct Party {
    Machine machine;
    dv::board::Library library{*machine.world};
    dv::wires::Wires wires{*machine.world, *machine.network};
    dv::streams::Streams streams{*machine.world, *machine.network};

    explicit Party(const std::string& name, const Machine& main, dv::MachineKind kind = dv::MachineKind::IPad, Start start = {})
        : machine(joining(name, kind, main, std::move(start))) {
        library.open();
    }
    World& w() { return *machine.world; }
};

// The main node with its board open.
struct Node {
    Machine machine;
    dv::board::Library library{*machine.world};

    explicit Node(Start start = {}) : machine(main_node("systems-main", std::move(start))) { library.open(); }
    World& w() { return *machine.world; }
};

// Something in an iPad's tree that dv.lifetime there takes away when its time is over; it isn't on the board, whose things every iPad has.
Id short_lived(World& w, Id ipad, uint64_t steps) { return w.create(ipad, dv::life::Lifetime{w.board_step() + steps}); }

double x_of(World& w, Id id) {
    const dv::WorldPlacement* at = w.alive(id) ? w.get<dv::WorldPlacement>(id) : nullptr;
    return at ? at->pos.x : 0;
}

dv::Placement at_x(double x) {
    dv::Placement at;
    at.pos.x = x;
    return at;
}

} // namespace

TEST_CASE("tree systems: a machine starts with the network and sync only; the rest of DaVinci's library runs there once it has joined, an iPad's on an iPad and a node's on a node") {
    Node main;
    Party pad("systems-pad", main.machine), node("systems-node", main.machine, dv::MachineKind::Node);
    const Names on_ipads = davincis(dv::MachineKind::IPad), on_nodes = davincis(dv::MachineKind::Node);
    for (Party* party : {&pad, &node}) {
        for (int i = 0; i < 3; ++i) party->w().step();
        CHECK(running(party->w(), on_ipads).empty());
        for (const char* name : {"dv.network", "dv.sync", "dv.payloads", "dv.sync.send"}) CHECK_MESSAGE(runs(party->w(), name), name);
    }
    Forest forest{main.machine, {&pad.machine, &node.machine}};
    const Id ipad = join(forest, pad.machine), other = join(forest, node.machine);
    CHECK(running(node.w(), on_ipads) == on_nodes);
    // The app adds the rest, which need its screen and its fingers.
    for (const std::string& name : on_nodes) CHECK_MESSAGE(runs(pad.w(), name), name);
    pad.w().system("dv.held", [](World&) {});
    CHECK(runs(pad.w(), "dv.held"));
    node.w().system("dv.held", [](World&) {});
    CHECK_FALSE(runs(node.w(), "dv.held"));
    CHECK(main.w().system(dv::Machine{other}, "dv.held"));
    CHECK(forest.until([&] { return runs(node.w(), "dv.held"); }));

    // Each over its own tree.
    const Id short_here = short_lived(main.w(), ipad, 20), child = main.w().create(dv::machines::board_of(main.w(), ipad), at_x(7));
    REQUIRE(forest.until([&] { return x_of(pad.w(), child) == 7; }));
    CHECK(forest.until([&] { return !pad.w().alive(short_here) && !main.w().alive(short_here); }));
    CHECK_FALSE(node.w().alive(child));
    CHECK(main.w().systems(dv::Machine{other}).size() == on_nodes.size() + 1);
}

TEST_CASE("tree systems: a system that is switched off for one iPad runs on the other, and stays off when the iPad and then the main node start again, until it is switched on") {
    ScratchDir dir;
    std::string address;
    Id first, second, kept;
    {
        Node main;
        dv::save::Saver saver(main.w(), dir.path, 7);
        address = address_of(*main.machine.stack);
        auto a = std::make_unique<Party>("systems-a", main.machine);
        Party b("systems-b", main.machine);
        Forest forest{main.machine, {&a->machine, &b.machine}};
        first = join(forest, a->machine);
        second = join(forest, b.machine);
        main.w().enable_system(dv::Machine{first}, kLifetime, false);
        main.w().remove_system(dv::Machine{first}, kClock);
        REQUIRE(forest.until([&] { return !runs(a->w(), kLifetime) && !runs(a->w(), kClock); }));
        CHECK(runs(b.w(), kLifetime));
        CHECK(runs(b.w(), kClock));
        kept = short_lived(main.w(), first, 5);
        const Id gone = short_lived(main.w(), second, 5);
        REQUIRE(forest.until([&] { return a->w().alive(kept) && !main.w().alive(gone); }));
        forest.run(20);
        CHECK(a->w().alive(kept));

        a.reset();
        a = std::make_unique<Party>("systems-a", main.machine);
        Forest back{main.machine, {&a->machine, &b.machine}};
        CHECK(join(back, a->machine) == first);
        back.run(20);
        CHECK(runs(a->w(), kDerive));
        CHECK_FALSE(runs(a->w(), kLifetime));
        CHECK_FALSE(runs(a->w(), kClock));
        CHECK(a->w().alive(kept));
        saver.flush();
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    loaded.world->payloads().backing = dv::save::payload_reader(dir.path);
    Start again;
    again.listen = address;
    again.world = std::move(loaded.world);
    Node main(std::move(again));
    Party a("systems-a", main.machine);
    Forest forest{main.machine, {&a.machine}};
    CHECK(join(forest, a.machine) == first);
    forest.run(20);
    CHECK(runs(a.w(), kDerive));
    CHECK_FALSE(runs(a.w(), kLifetime));
    CHECK_FALSE(runs(a.w(), kClock));
    CHECK(a.w().alive(kept));

    main.w().enable_system(dv::Machine{first}, kLifetime, true);
    CHECK(forest.until([&] { return !main.w().alive(kept); }));
    CHECK(runs(a.w(), kLifetime));
    CHECK_FALSE(runs(a.w(), kClock));
}

TEST_CASE("tree systems: an iPad's systems run on while its connection is down, and what the main node changed about them meanwhile reaches it when it is back") {
    Node main;
    Party pad("systems-pad", main.machine);
    Forest forest{main.machine, {&pad.machine}};
    const Id ipad = join(forest, pad.machine);
    const Id moving = main.w().create(dv::machines::board_of(main.w(), ipad), at_x(1));
    REQUIRE(forest.until([&] { return x_of(pad.w(), moving) == 1; }));

    pad.machine.stack->pause();
    main.w().enable_system(dv::Machine{ipad}, kLifetime, false);
    for (int i = 2; i < 30; ++i) {
        pad.w().set(moving, at_x(i));
        const Id gone = short_lived(pad.w(), ipad, 0);
        forest.step();
        CHECK(x_of(pad.w(), moving) == i);
        CHECK_FALSE(pad.w().alive(gone));
    }
    pad.machine.stack->unpause();
    REQUIRE(forest.until([&] { return !runs(pad.w(), kLifetime); }));
    const Id kept = short_lived(pad.w(), ipad, 0);
    forest.run(5);
    CHECK(pad.w().alive(kept));

    // Started again, it takes in what came without it.
    main.w().enable_system(dv::Machine{ipad}, kLifetime, true);
    CHECK(forest.until([&] { return !pad.w().alive(kept); }));
}

TEST_CASE("tree systems: how often an iPad's system runs goes there with it, and what the iPad's own code changes in its list is the main node's too") {
    Node main;
    Party pad("systems-pad", main.machine);
    Forest forest{main.machine, {&pad.machine}};
    const Id ipad = join(forest, pad.machine);
    main.w().set_how_often(dv::Machine{ipad}, kClock, dv::every(5));
    REQUIRE(forest.until([&] { return pad.w().how_often(kClock) == dv::every(5); }));
    pad.w().remove_system(dv::Machine{ipad}, kClock);
    CHECK(forest.until([&] { return !runs(pad.w(), kClock); }));
    Names left = davincis(dv::MachineKind::IPad);
    std::erase(left, kClock);
    CHECK(forest.until([&] {
        Names listed;
        for (const World::SystemInfo& s : main.w().systems(dv::Machine{ipad})) listed.push_back(s.name);
        return listed == left;
    }));
}

TEST_CASE("tree systems: an iPad that opens a full board over a slow link has its list, and runs by it, before most of what the board names is there") {
    constexpr int kThings = 200;
    constexpr size_t kOutline = 10 * 1024;
    Node main;
    register_types(main.w());
    Id ipad;
    {
        Party pad("systems-pad", main.machine);
        Forest forest{main.machine, {&pad.machine}};
        ipad = join(forest, pad.machine);
    }
    for (int i = 0; i < kThings; ++i) {
        const std::vector<std::byte> outline = bytes(kOutline, uint8_t(i));
        main.w().create(dv::machines::board_of(main.w(), ipad), Shape{main.w().payloads().put(outline.data(), outline.size(), main.w().step_number())});
    }
    main.w().step();

    UdpRelay relay(address_of(*main.machine.stack));
    relay.limit(1000000, std::chrono::milliseconds(5));
    Start slow;
    slow.main_address = relay.address();
    Party pad("systems-pad", main.machine, dv::MachineKind::IPad, std::move(slow));
    Forest forest{main.machine, {&pad.machine}};
    CHECK(join(forest, pad.machine) == ipad);
    CHECK(forest.until([&] { return runs(pad.w(), "dv.receive_events"); }));
    const uint64_t came = pad.machine.sync->payload_bytes();
    CHECK_MESSAGE(came < kThings * kOutline / 2, came << " bytes came before it");
}

} // namespace quic_test
