// The systems of a machine's tree over real stacks: the main node puts them there, sync carries them, and they run on that machine, over that tree only.
#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "forest.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::World;
using dv::tree_systems::davincis;
using dv::tree_systems::Listed;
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

// Stands in for what runs WebAssembly: what the code says is what becomes of it.
constexpr uint16_t kAgent = 3;
std::string run_text(World& w, const std::string& name, std::span<const std::byte> code, const dv::ipad_code::Place& place, dv::Author author,
                     std::function<void(const std::string&)> ended) {
    const std::string text(reinterpret_cast<const char*>(code.data()), code.size());
    if (text == "is broken") return "it is broken";
    if (w.has_system(name)) return name + " is already there";
    const bool before = !place.before.empty();
    w.agent_system(name, World::SystemFn([text, ended](World&) { if (text == "ends") ended("it ended"); }), {}, author, World::Place{World::Phase::Systems, before ? place.before : place.after, before});
    return {};
}

// On the main node: an agent's code in a machine's tree, new there or in the place of what has its name.
void put_code(World& w, Id machine, const std::string& name, const std::string& text) {
    std::vector<Listed> list = dv::tree_systems::list(w, machine).value();
    auto s = std::find_if(list.begin(), list.end(), [&](const Listed& each) { return each.name == name; });
    if (s == list.end()) s = list.insert(s, Listed{});
    s->name = name;
    s->code = w.payloads().put(text.data(), text.size(), w.step_number());
    s->since = w.step_number();
    s->author.agent = kAgent;
    s->why.clear();
    s->crashed = false;
    dv::tree_systems::set_list(w, machine, list);
}

std::string why_off(World& w, Id machine, const std::string& name) {
    for (const Listed& s : dv::tree_systems::list(w, machine).value_or(std::vector<Listed>()))
        if (s.name == name) return s.why;
    return {};
}

Names agents_own(World& w) {
    Names out;
    for (const World::SystemInfo& s : w.systems())
        if (s.author.agent == kAgent) out.push_back(s.name);
    return out;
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

TEST_CASE("tree systems: code by the name of something that an iPad runs from the start ends there, and that goes on") {
    Node main;
    Start start;
    start.sync.run_code = &run_text;
    Party pad("systems-pad", main.machine, dv::MachineKind::IPad, std::move(start));
    Forest forest{main.machine, {&pad.machine}};
    const Id ipad = join(forest, pad.machine);
    put_code(main.w(), ipad, "dv.sync", "runs");
    CHECK(forest.until([&] { return why_off(main.w(), ipad, "dv.sync") == "dv.sync is already there"; }));
    forest.run(5);
    CHECK(runs(pad.w(), "dv.sync"));
    const Id later = main.w().create(dv::machines::board_of(main.w(), ipad), at_x(3));
    CHECK(forest.until([&] { return x_of(pad.w(), later) == 3; }));
}

TEST_CASE("tree systems: agents' code runs on an iPad in the order of its list; what ends there is off on both sides with the reason, until other code takes its place") {
    Node main;
    Start start;
    start.sync.run_code = &run_text;
    Party pad("systems-pad", main.machine, dv::MachineKind::IPad, std::move(start)), plain("systems-plain", main.machine);
    Forest forest{main.machine, {&pad.machine, &plain.machine}};
    const Id ipad = join(forest, pad.machine), other = join(forest, plain.machine);
    put_code(main.w(), ipad, "first", "runs");
    put_code(main.w(), ipad, "second", "runs too");
    REQUIRE(forest.until([&] { return agents_own(pad.w()) == Names{"first", "second"}; }));
    CHECK(agents_own(plain.w()).empty());

    for (const char* ends : {"ends", "is broken"}) {
        put_code(main.w(), ipad, "first", ends);
        REQUIRE(forest.until([&] { return !why_off(main.w(), ipad, "first").empty(); }));
        CHECK(why_off(main.w(), ipad, "first") == (std::string(ends) == "ends" ? "it ended" : "it is broken"));
        forest.run(20);
        CHECK(agents_own(pad.w()) == Names{"second"});
        put_code(main.w(), ipad, "first", "runs again");
        CHECK(forest.until([&] { return agents_own(pad.w()) == Names{"first", "second"}; }));
        CHECK(why_off(main.w(), ipad, "first").empty());
    }
    main.w().enable_system(dv::Machine{ipad}, "second", false);
    CHECK(forest.until([&] { return agents_own(pad.w()) == Names{"first"}; }));
    main.w().remove_system(dv::Machine{ipad}, "first");
    CHECK(forest.until([&] { return agents_own(pad.w()).empty(); }));

    // One in the place of DaVinci's own, which can be put back.
    put_code(main.w(), ipad, kLifetime, "runs");
    CHECK(forest.until([&] { return agents_own(pad.w()) == Names{kLifetime}; }));
    main.w().remove_system(dv::Machine{ipad}, kLifetime);
    CHECK(main.w().system(dv::Machine{ipad}, kLifetime));
    CHECK(forest.until([&] { return agents_own(pad.w()).empty() && runs(pad.w(), kLifetime); }));

    put_code(main.w(), other, "first", "runs");
    CHECK(forest.until([&] { return why_off(main.w(), other, "first") == "this app can't run agents' code"; }));
}

} // namespace quic_test
