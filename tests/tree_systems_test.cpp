// The systems of a machine's tree, as the main node keeps them: what a first join puts there, the calls that change them, and starting late.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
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

TEST_CASE("tree systems: code that takes DaVinci's on_join_ipad away and adds its own says what a new iPad runs, also from a turn; an iPad there before keeps its own") {
    Main m;
    const Id before = m.join(1, MachineKind::IPad);
    m.w->stop_observer("on_join_ipad");
    const Id bare = m.join(2, MachineKind::IPad);
    CHECK(names_in(*m.w, bare).empty());
    m.w->on_add<IPad>("test.join", [](World& w, Id ipad) {
        w.set_deferred(true);
        w.system(Machine{ipad}, kClock);
        w.system(Machine{ipad}, kShape);
        w.enable_system(Machine{ipad}, kShape, false);
        w.set_deferred(false);
        CHECK(w.take_structure().empty());
    });
    const Id other = m.join(3, MachineKind::IPad);
    CHECK(names_in(*m.w, other) == Names{kClock, kShape});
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

    CHECK_FALSE(w.system(Machine{ipad}, kClock));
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

TEST_CASE("tree systems: whoever names a system that isn't there, or an entity that is no machine, is told") {
    Main m;
    World& w = *m.w;
    const Id ipad = m.join(1, MachineKind::IPad);
    const auto told = [&](const std::string& why) {
        const bool said = m.reports.size() == 1 && m.reports.front().find(why) != std::string::npos;
        if (!said) MESSAGE((m.reports.empty() ? std::string("nothing was reported") : m.reports.front()));
        m.reports.clear();
        return said;
    };
    CHECK_FALSE(w.system(Machine{ipad}, "dv.nothing"));
    CHECK(told("DaVinci's library has no system or observer named dv.nothing"));
    CHECK_FALSE(w.system(Machine{ipad}, "dv.sync"));
    CHECK(told("dv.sync"));
    w.remove_system(Machine{ipad}, "dv.nothing");
    CHECK(told("there is no system named dv.nothing"));
    w.set_how_often(Machine{ipad}, kClock, once());
    CHECK(told("can't be told to run once"));
    w.enable_system(Machine{machines::board_of(w, ipad)}, kClock, false);
    CHECK(told("is no machine"));
    CHECK(names_in(w, ipad) == davincis(MachineKind::IPad));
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
