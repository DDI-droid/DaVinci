// The systems of a machine's tree, as the main node keeps them: what a first join puts there, the calls that change them, and starting late.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "assets.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

using namespace dv;
using tree_systems::davincis;

namespace {

using Names = std::vector<std::string>;

constexpr const char* kClock = "dv.video.clock";
constexpr const char* kShape = "dv.ink.shape";
constexpr const char* kNeeded = "a machine needs it before its list can arrive";

Names names_in(World& w, Id machine) {
    Names out;
    for (const World::SystemInfo& s : w.systems(Machine{machine})) out.push_back(s.name);
    return out;
}

World::SystemInfo info(World& w, Id machine, const std::string& name) {
    for (const World::SystemInfo& s : w.systems(Machine{machine}))
        if (s.name == name) return s;
    return {};
}

bool contains(const Names& names, const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); }

// The main node's world with its pairing, and what it reports.
struct Main {
    std::unique_ptr<World> w;
    Names reports;

    explicit Main(std::unique_ptr<World> world = {}) : w(world ? std::move(world) : test_world(kNodeDevice)) {
        w->on_error = [this](const std::string& why) { reports.push_back(why); };
        register_framework(*w);
        if (!w->alive(kMainMachine)) {
            REQUIRE(w->create_with_id(kMainMachine));
            w->add<MainNode>(kMainMachine);
            w->set(kMainMachine, MachineKey{});
        }
        machines::install(*w);
    }
    // A machine says who it is, as it does each time it connects.
    Id join(uint8_t seed, MachineKind kind) {
        MachineArrived a;
        std::memset(a.key, seed, sizeof(a.key));
        a.kind = kind;
        w->emit(kMainMachine, a);
        w->step();
        return machines::find(*w, std::span<const uint8_t, 32>(a.key));
    }
    // Whether this is all that was reported since.
    bool told(const std::string& why) {
        const Names said = std::exchange(reports, {});
        if (said.size() == 1 && said.front().find(why) != std::string::npos) return true;
        const std::string first = said.empty() ? "nothing was reported" : std::to_string(said.size()) + " reported, first: " + said.front();
        MESSAGE((first + ", and not: " + why));
        return false;
    }
};

} // namespace

TEST_CASE("tree systems: a machine that joins a board for the first time gets DaVinci's own for its kind; one that comes back keeps what was set since") {
    Main m;
    const Id ipad = m.join(1, MachineKind::IPad), node = m.join(2, MachineKind::Node);
    CHECK(names_in(*m.w, ipad) == davincis(MachineKind::IPad));
    CHECK(names_in(*m.w, node) == davincis(MachineKind::Node));
    CHECK(contains(davincis(MachineKind::IPad), "dv.scene"));
    CHECK_FALSE(contains(davincis(MachineKind::Node), "dv.scene"));

    m.w->remove_system(Machine{ipad}, kShape);
    m.w->enable_system(Machine{ipad}, kClock, false);
    CHECK(m.join(1, MachineKind::IPad) == ipad);
    CHECK_FALSE(contains(names_in(*m.w, ipad), kShape));
    CHECK_FALSE(info(*m.w, ipad, kClock).on);
    CHECK(names_in(*m.w, node) == davincis(MachineKind::Node));
    CHECK(m.reports.empty());
}

TEST_CASE("tree systems: code that takes DaVinci's on_join_ipad away and adds its own says what a new iPad runs, beside the two that every machine runs; an iPad there before keeps its own") {
    Main m;
    const Id before = m.join(1, MachineKind::IPad);
    m.w->stop_observer("on_join_ipad");
    const Id bare = m.join(2, MachineKind::IPad);
    CHECK(names_in(*m.w, bare) == Names{"dv.text.changed", "dv.derive"});
    m.w->on_add<IPad>("test.join", [](World& w, Id ipad) {
        w.system(Machine{ipad}, kClock);
        w.system(Machine{ipad}, kShape);
        w.enable_system(Machine{ipad}, kShape, false);
    });
    const Id other = m.join(3, MachineKind::IPad);
    CHECK(names_in(*m.w, other) == Names{kShape, kClock, "dv.text.changed", "dv.derive"});
    CHECK_FALSE(info(*m.w, other, kShape).on);
    CHECK(names_in(*m.w, before) == davincis(MachineKind::IPad));
}

TEST_CASE("tree systems: a system of a machine's tree is switched off and on, told how often to run, taken out and put back, each in that tree only") {
    Main m;
    World& w = *m.w;
    const Id ipad = m.join(1, MachineKind::IPad), other = m.join(2, MachineKind::IPad);
    w.enable_system(Machine{ipad}, kClock, false);
    w.set_how_often(Machine{ipad}, kClock, every(5));
    CHECK_FALSE(info(w, ipad, kClock).on);
    CHECK(info(w, ipad, kClock).how_often == every(5));
    CHECK(info(w, other, kClock).on);
    CHECK(info(w, other, kClock).how_often == HowOften{});
    w.enable_system(Machine{ipad}, kClock, true);
    CHECK(info(w, ipad, kClock).on);

    w.remove_system(Machine{ipad}, kClock);
    CHECK_FALSE(contains(names_in(w, ipad), kClock));
    CHECK(contains(names_in(w, other), kClock));
    // Put back it runs as DaVinci adds it.
    CHECK(w.system(Machine{ipad}, kClock));
    CHECK(info(w, ipad, kClock).how_often == HowOften{});
    CHECK(m.reports.empty());

    // The main node's own tree is the one its own systems are in.
    CHECK(w.systems(Machine{kMainMachine}) == w.systems());
    w.enable_system(Machine{kMainMachine}, "dv.connection_ends", false);
    for (const World::SystemInfo& s : w.systems()) CHECK(s.on == (s.name != "dv.connection_ends"));
}

TEST_CASE("tree systems: a turn that changes the list of no machine, as before any iPad has joined, is told so and asks for nothing") {
    Main m;
    World& w = *m.w;
    w.set_deferred(true);
    CHECK_FALSE(w.system(Machine{}, kClock));
    CHECK(m.told("is no machine"));
    w.enable_system(Machine{}, kClock, false);
    CHECK(m.told("is no machine"));
    w.set_how_often(Machine{}, kClock, every(5));
    CHECK(m.told("is no machine"));
    w.remove_system(Machine{}, kClock);
    CHECK(m.told("is no machine"));
    w.system(Machine{}, "mine", [](World&) {});
    CHECK(m.told("is no machine"));
    w.system(Machine{}, "mine", [](World&) {}, asynchronous);
    CHECK(m.told("is no machine"));
    w.replace_system(Machine{}, kClock, [](World&) {});
    CHECK(m.told("is no machine"));
    w.on<MachineArrived>(Machine{}, "mine", [](World&, Id, const MachineArrived&) {});
    CHECK(m.told("is no machine"));
    w.set_deferred(false);
    CHECK(w.take_asks().empty());
}

TEST_CASE("tree systems: another node can run a system once but an iPad cannot") {
    Main m;
    World& w = *m.w;
    const Id node = m.join(1, MachineKind::Node), ipad = m.join(2, MachineKind::IPad);
    REQUIRE(w.system(Machine{node}, "dv.render"));
    w.set_how_often(Machine{node}, "dv.render", once_after(2));
    CHECK(info(w, node, "dv.render").how_often == once_after(2));
    CHECK(m.reports.empty());
    w.set_how_often(Machine{ipad}, kClock, once());
    CHECK(m.told("can't be told to run once"));
}

TEST_CASE("tree systems: whoever names a system that isn't there or is there already, or an entity that is no machine, is told") {
    Main m;
    World& w = *m.w;
    const Id ipad = m.join(1, MachineKind::IPad);
    CHECK_FALSE(w.system(Machine{ipad}, "dv.nothing"));
    CHECK(m.told("DaVinci has no system or observer named dv.nothing"));
    w.remove_system(Machine{ipad}, "dv.nothing");
    CHECK(m.told("there is no system named dv.nothing"));
    w.set_how_often(Machine{ipad}, kClock, once());
    CHECK(m.told("can't be told to run once"));
    w.enable_system(Machine{machines::board_of(w, ipad)}, kClock, false);
    CHECK(m.told("is no machine"));

    CHECK_FALSE(w.system(Machine{ipad}, kClock));
    CHECK(m.told("dv.video.clock is already in the tree"));
    w.enable_system(Machine{ipad}, kClock, false);
    CHECK_FALSE(w.system(Machine{ipad}, kClock));
    CHECK(m.told("it is DaVinci's own"));
    CHECK_FALSE(info(w, ipad, kClock).on);
    CHECK(names_in(w, ipad) == davincis(MachineKind::IPad));
}

TEST_CASE("tree systems: whoever starts one of DaVinci's own by a name that an agent's system has there is told whose it is") {
    Main m;
    World& w = *m.w;
    const Id ipad = m.join(1, MachineKind::IPad);
    std::vector<tree_systems::Listed> list = tree_systems::list(w, ipad).value();
    const auto clock = std::find_if(list.begin(), list.end(), [](const tree_systems::Listed& s) { return s.name == kClock; });
    REQUIRE(clock != list.end());
    clock->code = w.payloads().put("code", 4, w.step_number());
    clock->author.agent = 7;
    tree_systems::set_list(w, ipad, list);
    CHECK_FALSE(w.system(Machine{ipad}, kClock));
    CHECK(m.told("on: it is agent 7's"));
}

TEST_CASE("tree systems: what agents' code can't change on the main node it can't change for another machine, nor what that machine needs before its list is there; its author is told why") {
    constexpr const char* kSees = "it has to see every step";
    constexpr const char* kRuns = "it runs agents' code";
    const std::pair<const char*, const char*> fixed[] = {
        {"dv.derive", kSees},        {"dv.text.changed", kSees}, {"dv.save", kSees},     {"dv.code_process", kRuns}, {"dv.code_process.observers", kRuns}, //
        {"dv.network", kNeeded},     {"dv.sync", kNeeded},       {"dv.sync.send", kNeeded}, {"dv.payloads", kNeeded},   {"dv.load", kNeeded},
        {"dv.running", kNeeded},
    };
    Main m;
    World& w = *m.w;
    for (const MachineKind kind : {MachineKind::IPad, MachineKind::Node}) {
        const Id machine = m.join(kind == MachineKind::IPad ? 1 : 2, kind);
        for (const auto& [name, why] : fixed) {
            const std::string refused = std::string("agents' code can't change system ") + name + ": " + why;
            w.enable_system(Machine{machine}, name, false);
            CHECK(m.told(refused));
            w.set_how_often(Machine{machine}, name, every(5));
            CHECK(m.told(refused));
            w.remove_system(Machine{machine}, name);
            CHECK(m.told(refused));
        }
        CHECK_FALSE(w.system(Machine{machine}, "dv.sync"));
        CHECK(m.told(kNeeded));
        CHECK_FALSE(w.system(Machine{machine}, "dv.save"));
        CHECK(m.told(kSees));
        CHECK(names_in(w, machine) == davincis(kind));
        CHECK(info(w, machine, "dv.derive").on);
        CHECK(info(w, machine, "dv.derive").how_often == HowOften{});
        CHECK(contains(davincis(kind), "dv.receive_events"));
        CHECK(contains(davincis(kind), "dv.send_events"));
    }
}

TEST_CASE("tree systems: another node may be given what only iPads get when they join, such as the scene, in the order a step runs them") {
    Main m;
    const Id node = m.join(1, MachineKind::Node);
    for (const char* name : {"dv.render", "dv.scene"}) CHECK(m.w->system(Machine{node}, name));
    Names all = davincis(MachineKind::Node);
    all.insert(all.end(), {"dv.scene", "dv.render"});
    CHECK(names_in(*m.w, node) == all);
    CHECK(m.reports.empty());
}

TEST_CASE("tree systems: a turn asks for what it changes in a machine's list, so one that crashes leaves the list as it was") {
    using Kind = World::SystemAsk::Kind;
    Main m;
    World& w = *m.w;
    const Id ipad = m.join(1, MachineKind::IPad);
    const Hash128 before = w.get<TreeSystems>(ipad)->list;
    w.set_deferred(true);
    w.system(Machine{ipad}, kClock);
    w.enable_system(Machine{ipad}, kShape, false);
    w.set_how_often(Machine{ipad}, kClock, every(5));
    w.remove_system(Machine{ipad}, kClock);
    w.set_deferred(false);
    CHECK(w.get<TreeSystems>(ipad)->list == before);
    const std::vector<World::SystemAsk> asked = w.take_asks();
    REQUIRE(asked.size() == 4);
    const Kind kinds[] = {Kind::Start, Kind::Enable, Kind::SetHowOften, Kind::Remove};
    for (size_t i = 0; i < asked.size(); ++i) {
        CHECK(asked[i].kind == kinds[i]);
        CHECK(asked[i].machine == ipad);
        CHECK(asked[i].name == (i == 1 ? kShape : kClock));
    }
    CHECK_FALSE(asked[1].on);
    CHECK(asked[2].how_often == every(5));
}

TEST_CASE("tree systems: a machine's list is saved with the board and read as the board opens again, before anything asks for it") {
    ScratchDir dir;
    Id ipad;
    {
        Main m;
        save::Saver saver(*m.w, dir.path, 1);
        ipad = m.join(1, MachineKind::IPad);
        m.w->remove_system(Machine{ipad}, kShape);
        m.w->step();
        saver.flush();
    }
    save::Loaded loaded = save::load(dir.path);
    REQUIRE(loaded.world);
    loaded.world->payloads().backing = save::payload_reader(dir.path);
    Main m(std::move(loaded.world));
    board::Library library(*m.w);
    library.open();
    tree_systems::open(*m.w);
    for (int i = 0; i < 1000 && !m.w->payloads().has(m.w->get<TreeSystems>(ipad)->list); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        m.w->step();
    }
    Names kept = davincis(MachineKind::IPad);
    std::erase(kept, kShape);
    CHECK(names_in(*m.w, ipad) == kept);
    CHECK(m.join(1, MachineKind::IPad) == ipad);
    CHECK(names_in(*m.w, ipad) == kept);
    CHECK(m.reports.empty());
}

TEST_CASE("tree systems: an agent's code that a machine's list names is saved with the board, with who wrote it and why it ended") {
    ScratchDir dir;
    const std::string text = "stands for WebAssembly";
    Id ipad;
    tree_systems::Listed fall;
    {
        Main m;
        save::Saver saver(*m.w, dir.path, 1);
        ipad = m.join(1, MachineKind::IPad);
        fall.name = "fall";
        fall.phase = World::Phase::Observers;
        fall.code = m.w->payloads().put(text.data(), text.size(), m.w->step_number());
        fall.snippet = 4;
        fall.since = 9;
        fall.author.agent = 7;
        fall.author_on = false;
        fall.why = "it ended";
        fall.crashed = true;
        tree_systems::Listed reason = fall;
        reason.name = "reason without a crash";
        reason.why = "a replacement was refused";
        reason.crashed = false;
        std::vector<tree_systems::Listed> list = tree_systems::list(*m.w, ipad).value();
        list.push_back(reason);
        list.push_back(fall);
        tree_systems::set_list(*m.w, ipad, list);
        for (int i = 0; i < 3; ++i) m.w->step();
        saver.flush();
    }
    save::Loaded loaded = save::load(dir.path);
    REQUIRE(loaded.world);
    World& w = *loaded.world;
    w.payloads().backing = save::payload_reader(dir.path);
    const Hash128 list = w.get<TreeSystems>(ipad)->list;
    const auto here = [&](Hash128 h) {
        for (int i = 0; i < 1000 && !w.payloads().fetch(h, w.step_number()); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            w.step();
        }
        return w.payloads().fetch(h, w.step_number());
    };
    REQUIRE(here(list));
    const std::vector<tree_systems::Listed> saved = tree_systems::read(w, list).value();
    REQUIRE(saved.size() >= 2);
    const tree_systems::Listed& reason = saved[saved.size() - 2];
    CHECK(reason.name == "reason without a crash");
    CHECK(reason.why == "a replacement was refused");
    CHECK_FALSE(reason.crashed);
    const tree_systems::Listed& back = saved.back();
    CHECK(back.name == fall.name);
    CHECK(back.phase == fall.phase);
    CHECK(back.snippet == fall.snippet);
    CHECK(back.since == fall.since);
    CHECK(back.author.agent == fall.author.agent);
    CHECK_FALSE(back.author_on);
    CHECK(back.why == fall.why);
    CHECK(back.crashed);
    const PayloadBytes* code = here(back.code);
    REQUIRE(code);
    CHECK(std::string(reinterpret_cast<const char*>(code->data()), code->size()) == text);
}

TEST_CASE("tree systems: dv.derive that starts after steps went by without it places everything that is there") {
    const auto w = test_world(kNodeDevice);
    board::Library library(*w);
    library.open();
    Placement at;
    at.pos.x = 10;
    const Id parent = w->create({}, at), child = w->create(parent, at);
    w->step();
    const auto x_of = [&](Id id) { return w->get<WorldPlacement>(id)->pos.x; };
    REQUIRE(x_of(child) == 20);
    w->stop_system("dv.derive");
    at.pos.x = 100;
    w->set(parent, at);
    const Id late = w->create(parent, at);
    w->step();
    CHECK(x_of(child) == 20);
    CHECK_FALSE(w->has<WorldPlacement>(late));
    CHECK(w->system("dv.derive"));
    w->step();
    CHECK(x_of(child) == 110);
    REQUIRE(w->has<WorldPlacement>(late));
    CHECK(x_of(late) == 200);
}

TEST_CASE("tree systems: text that changed while neither of text's systems ran is laid out once they do") {
    const auto w = test_world(kNodeDevice);
    board::Library library(*w);
    library.open();
    const std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    const Id words = text::create(*w, "before", text::add_font(*w, font.data(), font.size()));
    // The second step looks at what the first one laid out, and then nothing waits.
    for (int i = 0; i < 2; ++i) w->step();
    for (const char* name : {"dv.text.layout", "dv.text.changed"}) w->stop_system(name);
    text::set_text(*w, words, "quite another text");
    for (int i = 0; i < 3; ++i) w->step();
    CHECK(text::needs_layout(*w, words));
    for (const char* name : {"dv.text.layout", "dv.text.changed"}) CHECK(w->system(name));
    for (int i = 0; i < 3; ++i) w->step();
    CHECK_FALSE(text::needs_layout(*w, words));
}

TEST_CASE("tree systems: a scene that starts after steps went by without it shows what came and drops what went meanwhile") {
    const auto w = test_world(kNodeDevice);
    board::Library library(*w);
    library.open();
    render::GpuScene scene(*w, library.order());
    render::add_ready_made_makers(scene);
    const auto stroke = [&] {
        const std::vector<ink::Sample> line = {{0, 0, 0.5f, 0}, {20, 0, 0.5f, 8}, {40, 0, 0.5f, 16}};
        return ink::create(*w, line, ink::Brush{});
    };
    const Id first = stroke();
    w->step();
    scene.update(~0u);
    REQUIRE(scene.order().size() == 1);
    w->stop_system("dv.scene");
    stroke();
    stroke();
    w->step();
    w->destroy(first);
    w->step();
    CHECK(w->system("dv.scene"));
    w->step();
    scene.update(~0u);
    CHECK(scene.order().size() == 2);
}
