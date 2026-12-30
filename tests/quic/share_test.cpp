// Several iPads on one board, over real stacks: each has its own tree, and dv.share on the main node keeps what is under their boards the same.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/render/description.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace sharetest {
struct Paint {
    int32_t red = 0, green = 0, blue = 0;
    bool operator==(const Paint&) const = default;
};
// Names another entity of the board.
struct Link {
    dv::Id to;
};
} // namespace sharetest

DV_FIELDS(sharetest::Paint, red, green, blue)
DV_FIELDS(sharetest::Link, to)

namespace quic_test {
namespace {

using dv::Placement;
using dv::Vec2d;
using dv::input::Held;
using dv::input::Phase;
using dv::input::Stage;
using dv::input::Tap;
using sharetest::Link;
using sharetest::Paint;
namespace ink = dv::ink;
namespace input = dv::input;
namespace share = dv::share;

constexpr std::array<const char*, 4> kNames = {"share-a", "share-b", "share-c", "share-d"};
constexpr float kBox = 100;
constexpr uint16_t kAgent = 3;
const Tune kDropsSoon = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };

// One iPad: its machine with the board library open.
struct Pad {
    Pad(const std::string& name, const Machine& main, Start options) : m(joining(name, dv::MachineKind::IPad, main, std::move(options))), library(*m.world) {
        library.open();
    }
    World& w() { return *m.world; }

    Machine m;
    dv::board::Library library;
    Id machine, board;
};

// The entity its copies are copies of, by which the same one is told in every tree.
Id original(World& main, Id id) {
    const share::Copy* copy = main.alive(id) ? main.get<share::Copy>(id) : nullptr;
    return copy ? copy->of : id;
}

// What a world holds of one entity, field by field; an entity it names is told by its original, one that is gone as gone.
std::string text_of(World& main, World& w, Id id) {
    std::string out = "under " + std::to_string(original(main, w.parent(id)).v);
    dv::sync::each_component(w, id, [&](dv::TypeId t, const void* value, size_t) {
        const dv::TypeInfo& type = w.store().type(t);
        out += "; " + std::string(type.name.view());
        for (const dv::FieldInfo& f : type.fields)
            for (uint32_t i = 0; i < f.count; ++i) {
                const std::byte* at = static_cast<const std::byte*>(value) + f.offset + size_t(i) * f.size;
                if (f.kind == dv::Scalar::Id) {
                    Id named;
                    std::memcpy(&named, at, sizeof(named));
                    out += main.alive(named) ? " " + std::to_string(original(main, named).v) : named ? " gone" : " none";
                } else {
                    uint64_t bits = 0;
                    for (size_t b = 0; b < f.size; ++b) bits = bits * 31 + uint8_t(at[b]);
                    out += " " + std::to_string(bits);
                }
            }
    });
    return out;
}

using Texts = std::map<uint64_t, std::string>;

// Everything a world holds under an iPad's board, by original.
Texts texts_of(World& main, World& w, Id board) {
    Texts out;
    std::vector<Id> below{board};
    for (size_t i = 0; i < below.size(); ++i) {
        for (dv::Handle kid : w.kids(below[i])) below.push_back(kid.id);
        out[original(main, below[i]).v] = i ? text_of(main, w, below[i]) : "board";
    }
    return out;
}

// The first entity two trees differ in, and how; null when they don't.
std::pair<Id, std::string> first_difference(const Texts& a, const Texts& b) {
    for (const auto& [v, text] : a) {
        const auto other = b.find(v);
        if (other == b.end()) return {Id(v), "is missing, not '" + text + "'"};
        if (other->second != text) return {Id(v), "is '" + other->second + "', not '" + text + "'"};
    }
    for (const auto& [v, text] : b)
        if (!a.count(v)) return {Id(v), "is there too: '" + text + "'"};
    return {};
}

// The main node with its board open, and the iPads on it.
struct Shared {
    explicit Shared(size_t count, Start options = {}) : main(main_node("share-main", std::move(options))), library(std::in_place, *main.world), forest{main, {}} {
        library->open();
        w().type<Paint>();
        w().type<Link>();
        for (size_t i = 0; i < count; ++i) add(kNames[i]);
    }
    World& w() { return *main.world; }
    Pad& pad(size_t i) { return *pads[i]; }

    // The main node stops and starts from its save, with what its agents' code does before the first step.
    void start_again(const std::function<void(World&)>& code = {}) {
        ScratchDir dir;
        {
            dv::save::Saver saver(w(), dir.path, 5);
            w().step();
            saver.flush();
        }
        Start again{.listen = address_of(*main.stack)};
        library.reset();
        main.stop();
        dv::save::Loaded loaded = dv::save::load(dir.path);
        REQUIRE(loaded.world);
        again.world = std::move(loaded.world);
        main = main_node("share-main", std::move(again));
        library.emplace(w()).open();
        if (code) code(w());
    }

    Pad& add(const std::string& name, Start options = {}) {
        pads.push_back(std::make_unique<Pad>(name, main, std::move(options)));
        Pad& p = *pads.back();
        forest.machines.push_back(&p.m);
        p.machine = join(forest, p.m);
        REQUIRE(forest.until([&] { return bool(p.board = machines::own_board(p.w())); }));
        return p;
    }
    // The same entity in that iPad's tree.
    Id at(const Pad& p, Id id) { return share::in_tree(w(), id, p.machine); }
    // Whether it holds for the entity in every iPad's tree, on the main node and on the iPad.
    bool everywhere(Id id, const std::function<bool(World&, Id)>& holds) {
        return std::all_of(pads.begin(), pads.end(), [&](const auto& p) {
            const Id there = at(*p, id);
            return there && p->w().alive(there) && holds(w(), there) && holds(p->w(), there);
        });
    }
    bool nowhere(const std::vector<Id>& ids) {
        return std::all_of(ids.begin(), ids.end(), [&](Id id) {
            return !w().alive(id) && std::none_of(pads.begin(), pads.end(), [&](const auto& p) { return p->w().alive(id); });
        });
    }
    // The entity's ids in all trees.
    std::vector<Id> all_of(Id id) {
        std::vector<Id> out;
        for (const auto& p : pads) out.push_back(at(*p, id));
        return out;
    }
    // Steps only the main node and these iPads, until the condition holds.
    bool until_among(std::initializer_list<Pad*> stepping, const std::function<bool()>& done) {
        return wait_until(
            [&] {
                w().step();
                for (Pad* p : stepping) p->w().step();
                return done();
            },
            kJoinMs);
    }
    // Changes a world in one step of its own, as a system there does.
    static void in_a_step(World& world, const World::SystemFn& change) {
        world.system("test.change", change, dv::once());
        world.step();
    }
    // Until what was sent is at the other side, which reads it in its next step.
    static void travel() { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
    // How the iPads' trees differ from the first one's on the main node; empty when they are all the same.
    std::string unlike() {
        const Texts first = texts_of(w(), w(), pads.front()->board);
        for (const auto& p : pads)
            for (World* world : {&w(), &p->w()})
                if (const auto [id, how] = first_difference(first, texts_of(w(), *world, p->board)); id) {
                    const Id there = at(*p, id);
                    return "for iPad " + std::to_string(p->machine.device()) + (world == &w() ? " on the main node " : " itself ") + std::to_string(id.v) + " " + how + "; sync there: " +
                           p->m.sync->describe(there) + "; on the main node: " + main.sync->describe(there);
                }
        return {};
    }
    bool all_sent() {
        return std::all_of(pads.begin(), pads.end(), [](const auto& p) { return p->m.sync->joined() && p->m.sync->outbox() == 0; });
    }
    // How far each side is with what the other sent.
    std::string syncs() {
        std::string out = "\nmain node: " + main.sync->describe();
        for (const auto& p : pads) out += "\niPad " + std::to_string(p->machine.device()) + ": " + p->m.sync->describe();
        return out;
    }
    // Steps until all trees are the same, and past the hash check, which must have found nothing to repair.
    void settle(int timeout_ms = kJoinMs) {
        const bool alike = forest.until([&] { return all_sent() && unlike().empty(); }, timeout_ms);
        CHECK_MESSAGE(alike, (unlike() + syncs()));
        forest.run(150);
        CHECK(unlike() == "");
        for (const auto& p : pads) CHECK(p->m.sync->repairs() == 0);
    }
    // An entity an iPad makes on its board, once every iPad has it.
    Id make(Pad& p, const Paint& paint, Id parent = {}) {
        const Id id = p.w().create(parent ? parent : p.board);
        p.w().set(id, Placement{});
        p.w().set(id, paint);
        const bool there = forest.until([&] { return everywhere(id, [&](World& world, Id e) { return paint_of(world, e) == paint; }); });
        REQUIRE(there);
        return id;
    }
    static std::optional<Paint> paint_of(World& w, Id id) { return w.alive(id) ? w.read<Paint>(id) : std::nullopt; }
    bool painted(Id id, const Paint& paint) {
        return everywhere(id, [&](World& world, Id e) { return paint_of(world, e) == paint; });
    }

    Machine main;
    std::optional<dv::board::Library> library;
    std::vector<std::unique_ptr<Pad>> pads;
    Forest forest;
};

// The wires of the main node and of every iPad, as their programs have them.
struct Wiring {
    explicit Wiring(Shared& s) : main(s.w(), *s.main.network) {
        for (const auto& p : s.pads) pads.push_back(std::make_unique<dv::wires::Wires>(p->w(), *p->m.network));
    }
    dv::wires::Wires main;
    std::vector<std::unique_ptr<dv::wires::Wires>> pads;
};

// Something on a board whose taps also go to the main node, as a button of agents' code.
Id button_on(World& w, Id board) {
    const Id button = w.create(board);
    w.set(button, dv::SendTo<Tap>{dv::kMainMachine});
    return button;
}

// An iPad's finger and the view it looks through; the board is shown one to one.
struct Finger {
    explicit Finger(Pad& pad) : w(pad.w()), holds(w), view(w.create(pad.machine)), part(w.create(pad.machine)) {
        w.set(view, dv::ViewState{});
        w.add<dv::InputSource>(part);
        w.set(part, dv::InputCategory{input::Source::Finger});
        w.set(part, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        router = std::make_unique<input::Router>(w, pad.library.picking(), view);
        input::install(*router, holds);
        w.on<input::Interaction>([this](World&, Id, const input::Interaction& i) { stages.push_back(i.stage); });
    }
    void touch(Phase phase, Vec2d where) {
        router->on_screen(w.board_step(), 1);
        input::Input in;
        in.phase = phase;
        in.pointer = pointer;
        in.source = part;
        in.at = where;
        in.screen = {float(where.x), float(where.y)};
        router->feed(in);
        router->tick(0);
        w.dispatch();
    }
    void down(Vec2d where) {
        ++pointer;
        touch(Phase::Down, where);
    }

    World& w;
    input::LocalHolds holds;
    Id view, part;
    std::unique_ptr<input::Router> router;
    input::PointerId pointer = 0;
    std::vector<Stage> stages;
};

// A box that fingers drag, on every iPad; bounds never sync, so each iPad's own is given its.
Id draggable(Shared& s) {
    const Id box = s.make(s.pad(0), Paint{1, 1, 1});
    s.pad(0).w().set(box, input::Draggable{});
    REQUIRE(s.forest.until([&] { return s.everywhere(box, [](World& w, Id id) { return w.has<input::Draggable>(id); }); }));
    for (const auto& p : s.pads) p->w().set(s.at(*p, box), dv::Bounds{{0, 0, 0}, {kBox, kBox, 0}});
    s.forest.run(5);
    return box;
}

double x_of(World& w, Id id) { return w.get<Placement>(id)->pos.x; }

// The view whose finger holds the entity; none when nobody does.
Id holder(World& w, Id id) {
    const Held* held = w.get<Held>(id);
    return held ? held->viewer : Id{};
}

std::vector<ink::Sample> pen(int n) {
    std::vector<ink::Sample> out;
    for (int i = 0; i < n; ++i)
        out.push_back({float(i) * 3.0f, std::sin(float(i) * 0.2f) * 20.0f, 0.4f + 0.3f * std::sin(float(i) * 0.05f), float(i) * 1000.f / 240.f});
    return out;
}

bool same(const std::vector<dv::Vec2>& a, const std::vector<dv::Vec2>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(dv::Vec2)) == 0;
}

TEST_CASE("sync: sharing: a stroke drawn on one iPad shows on the others while it is drawn, and finished it is exactly the same on all") {
    Shared s(3);
    World& w = s.pad(0).w();
    const std::vector<ink::Sample> points = pen(180);
    const Id stroke = ink::begin(w, ink::Brush{}, ink::Pen{}, Placement{}, s.pad(0).board);
    for (size_t i = 0; i < points.size(); i += 6) {
        ink::add(w, stroke, std::span<const ink::Sample>(points).subspan(i, 6));
        s.forest.run(1);
    }
    REQUIRE(s.forest.until([&] {
        return s.everywhere(stroke, [&](World& world, Id id) { return world.has<ink::Stroke>(id) && same(ink::outline(world, id), ink::outline(w, stroke)); });
    }));
    CHECK_FALSE(ink::outline(w, stroke).empty());
    CHECK(w.get<ink::Stroke>(stroke)->complete == 0);

    ink::end(w, stroke);
    REQUIRE(s.forest.until([&] {
        return s.everywhere(stroke, [&](World& world, Id id) {
            const ink::Stroke* there = world.get<ink::Stroke>(id);
            return there && there->complete == 1 && there->samples == w.get<ink::Stroke>(stroke)->samples && same(ink::outline(world, id), ink::outline(w, stroke));
        });
    }));
    for (const auto& p : s.pads) {
        const Id there = s.at(*p, stroke);
        CHECK(p->w().parent(there) == p->board);
        CHECK(machines::machine_of(s.w(), there) == p->machine);
        CHECK(original(s.w(), there) == stroke);
    }
    s.settle();
}

TEST_CASE("sync: sharing: however often the hash check runs, it finds nothing to repair while a stroke is drawn") {
    const std::vector<ink::Sample> points = pen(180);
    for (const uint32_t every : {2u, 3u, 5u, 13u}) {
        CAPTURE(every);
        Start options;
        options.sync.timing.summary_every = every;
        Shared s(3, std::move(options));
        World& w = s.pad(0).w();
        for (int time = 0; time < 5; ++time) {
            CAPTURE(time);
            const Id stroke = ink::begin(w, ink::Brush{}, ink::Pen{}, Placement{}, s.pad(0).board);
            for (size_t i = 0; i < points.size(); i += 6) {
                ink::add(w, stroke, std::span<const ink::Sample>(points).subspan(i, 6));
                s.forest.run(1);
            }
            ink::end(w, stroke);
            s.forest.run(int(4 * every));
            for (const auto& p : s.pads) CHECK(p->m.sync->repairs() == 0);
        }
        s.settle();
    }
}

TEST_CASE("sync: sharing: two iPads that change different fields of one component before hearing of each other both keep theirs, on every iPad") {
    Shared s(3);
    const Id box = s.make(s.pad(0), Paint{1, 1, 1});
    s.pad(0).w().write<Paint>(box)->red = 2;
    s.pad(1).w().write<Paint>(s.at(s.pad(1), box))->green = 3;
    CHECK(s.forest.until([&] { return s.painted(box, {2, 3, 1}); }));
    s.settle();
    CHECK(s.painted(box, {2, 3, 1}));

    // One keeps changing a field while another changes a second one.
    for (int i = 1; i <= 90; ++i) {
        s.pad(0).w().write<Paint>(box)->red = 100 + i;
        if (i == 40) s.pad(2).w().write<Paint>(s.at(s.pad(2), box))->blue = 9;
        s.forest.run(1);
    }
    CHECK(s.forest.until([&] { return s.painted(box, {190, 3, 9}); }));
    s.settle();
    CHECK(s.painted(box, {190, 3, 9}));
}

TEST_CASE("sync: sharing: when two iPads change the same field before hearing of each other, the last to reach the main node wins on all three") {
    Shared s(3);
    const Id box = s.make(s.pad(0), Paint{1, 1, 1});
    for (const auto& [first, last] : {std::pair(0, 1), std::pair(1, 0), std::pair(2, 1)}) {
        Pad& early = s.pad(size_t(first));
        Pad& late = s.pad(size_t(last));
        const int32_t value = 10 * (first + 1) + 100 * (last + 1);
        early.w().write<Paint>(s.at(early, box))->red = value;
        late.w().write<Paint>(s.at(late, box))->red = value + 1;
        // The first one's is in the last one's tree on the main node before the last one's leaves its iPad.
        REQUIRE(s.until_among({&early}, [&] { return Shared::paint_of(s.w(), s.at(late, box))->red == value; }));
        CHECK(s.forest.until([&] { return s.painted(box, {value + 1, 1, 1}); }));
        s.settle();
        CHECK(s.painted(box, {value + 1, 1, 1}));
    }
}

TEST_CASE("sync: sharing: a field that has parts, as a position does, is one field: the last iPad's stays whole beside what the other changed") {
    Shared s(3);
    const Id box = s.make(s.pad(0), Paint{1, 1, 1});
    const Id there = s.at(s.pad(1), box);
    {
        const auto place = s.pad(0).w().write<Placement>(box);
        place->pos = {10, 0, 0};
        place->layer = 4;
    }
    s.pad(1).w().write<Placement>(there)->pos = {0, 20, 0};
    REQUIRE(s.until_among({&s.pad(0)}, [&] { return x_of(s.w(), there) == 10; }));
    const auto both = [](World& w, Id id) {
        const Placement* place = w.get<Placement>(id);
        return place->pos.x == 0 && place->pos.y == 20 && place->layer == 4;
    };
    CHECK(s.forest.until([&] { return s.everywhere(box, both); }));
    s.settle();
    CHECK(s.everywhere(box, both));
}

TEST_CASE("sync: sharing: a change the main node makes in one iPad's tree beats what another iPad changed before hearing of it, on all three") {
    Shared s(3);
    const Id box = s.make(s.pad(0), Paint{1, 1, 1});
    s.pad(0).w().write<Paint>(box)->red = 10;
    s.w().write<Paint>(s.at(s.pad(2), box))->red = 5;
    REQUIRE(s.until_among({}, [&] { return Shared::paint_of(s.w(), box)->red == 5; }));
    CHECK(s.forest.until([&] { return s.painted(box, {5, 1, 1}); }));
    s.settle();
    CHECK(s.painted(box, {5, 1, 1}));
}

TEST_CASE("sync: sharing: what a finger holds on one iPad nobody else can grab until it lets go") {
    Shared s(3);
    const Id box = draggable(s);
    Finger a(s.pad(0)), b(s.pad(1));
    a.down({50, 50});
    a.touch(Phase::Move, {90, 50});
    REQUIRE(s.forest.until([&] { return s.everywhere(box, [&](World& w, Id id) { return holder(w, id) == a.view && x_of(w, id) == 40; }); }));

    b.down({60, 50});
    b.touch(Phase::Move, {60, 90});
    CHECK(b.stages == std::vector<Stage>{Stage::Refused});
    b.touch(Phase::Up, {60, 90});
    a.touch(Phase::Move, {150, 50});
    CHECK(s.forest.until([&] { return s.everywhere(box, [&](World& w, Id id) { return holder(w, id) == a.view && x_of(w, id) == 100; }); }));

    a.touch(Phase::Up, {150, 50});
    REQUIRE(s.forest.until([&] { return s.everywhere(box, [&](World& w, Id id) { return !holder(w, id); }); }));
    b.stages.clear();
    b.down({150, 50});
    b.touch(Phase::Move, {190, 50});
    CHECK(s.forest.until([&] { return s.everywhere(box, [&](World& w, Id id) { return holder(w, id) == b.view && x_of(w, id) == 140; }); }));
    b.touch(Phase::Up, {190, 50});
    CHECK(b.stages.back() == Stage::Ended);
    s.settle();
    CHECK(s.everywhere(box, [](World& w, Id id) { return !holder(w, id) && x_of(w, id) == 140; }));
}

TEST_CASE("sync: sharing: when two iPads grab the same box before hearing of each other the last to reach the main node holds it, and the other's finger lets go") {
    Shared s(3);
    const Id box = draggable(s);
    Finger a(s.pad(0)), b(s.pad(1));
    a.down({50, 50});
    a.touch(Phase::Move, {90, 50});
    b.down({60, 50});
    b.touch(Phase::Move, {60, 90});
    CHECK(a.stages.front() == Stage::Began);
    CHECK(b.stages.front() == Stage::Began);
    REQUIRE(s.until_among({&s.pad(0)}, [&] { return holder(s.w(), s.at(s.pad(1), box)) == a.view; }));
    REQUIRE(s.forest.until([&] { return s.everywhere(box, [&](World& w, Id id) { return holder(w, id) == b.view; }); }));

    a.touch(Phase::Move, {300, 300});
    CHECK(a.stages.back() == Stage::Cancelled);
    b.touch(Phase::Move, {60, 120});
    s.forest.run(20);
    CHECK(s.everywhere(box, [&](World& w, Id id) { return holder(w, id) == b.view && w.get<Placement>(id)->pos.y == 70 && x_of(w, id) < 50; }));
    a.touch(Phase::Up, {300, 300});
    b.touch(Phase::Up, {60, 120});
    CHECK(b.stages.back() == Stage::Ended);
    s.settle();
    CHECK(s.everywhere(box, [](World& w, Id id) { return !holder(w, id) && w.get<Placement>(id)->pos.y == 70; }));
}

TEST_CASE("sync: sharing: an iPad that was away gets what it missed, and the others get what it did meanwhile") {
    Shared s(3);
    Pad& a = s.pad(0);
    Pad& c = s.pad(2);
    const Id box = s.make(a, Paint{1, 1, 1}), gone_here = s.make(a, Paint{2, 2, 2}), gone_there = s.make(a, Paint{3, 3, 3});
    const std::vector<Id> gone = s.all_of(gone_here), also_gone = s.all_of(gone_there);

    c.m.stack->pause();
    REQUIRE(s.until_among({&s.pad(0), &s.pad(1)}, [&] { return !up(s.w(), kMainMachine, c.machine); }));
    const Id made_here = a.w().create(a.board), made_there = c.w().create(c.board);
    a.w().set(made_here, Paint{4, 4, 4});
    c.w().set(made_there, Paint{5, 5, 5});
    for (int i = 1; i <= 50; ++i) {
        a.w().write<Paint>(box)->red = i;
        c.w().write<Paint>(s.at(c, box))->green = 100 + i;
        s.forest.run(1);
    }
    a.w().destroy(gone_here);
    c.w().destroy(s.at(c, gone_there));
    s.forest.run(20);
    CHECK(Shared::paint_of(c.w(), s.at(c, box)) == Paint{1, 150, 1});
    CHECK(Shared::paint_of(s.w(), s.at(c, box)) == Paint{50, 1, 1});
    CHECK(Shared::paint_of(s.pad(1).w(), s.at(s.pad(1), box)) == Paint{50, 1, 1});

    c.m.stack->unpause();
    CHECK(s.forest.until([&] { return s.painted(box, {50, 150, 1}) && s.painted(made_here, {4, 4, 4}) && s.painted(made_there, {5, 5, 5}); }, 4 * kJoinMs));
    CHECK(s.forest.until([&] { return s.nowhere(gone) && s.nowhere(also_gone); }));
    s.settle();
    CHECK(s.painted(box, {50, 150, 1}));
}

TEST_CASE("sync: sharing: an iPad that joins a board of 100,000 entities gets them all, and takes part from then on") {
    const int32_t many = int32_t(100000 / kSlowdown);
    Shared s(1);
    Pad& a = s.pad(0);
    std::vector<Id> made;
    for (int32_t i = 0; i < many; ++i) {
        made.push_back(s.w().create(i % 10 ? made[size_t(i - i % 10)] : a.board));
        s.w().set(made.back(), Placement{});
        s.w().set(made.back(), Paint{i, 1, 1});
    }
    const auto count = [](World& w) {
        size_t n = 0;
        w.query<const Paint>().each([&](Id, const Paint&) { ++n; });
        return n;
    };
    REQUIRE(s.forest.until([&] { return count(a.w()) == size_t(many); }, 4 * kJoinMs));
    size_t copies = 0;
    s.w().query<const share::Copy>().each([&](Id, const share::Copy&) { ++copies; });
    CHECK(copies == 0);

    const auto began = std::chrono::steady_clock::now();
    Pad& b = s.add(kNames[1]);
    REQUIRE(s.forest.until([&] { return count(b.w()) == size_t(many); }, 4 * kJoinMs));
    MESSAGE("an iPad that joins ", many, " entities has them after ",
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count(), " ms");
    CHECK(s.unlike() == "");

    const Id one = made[made.size() / 2];
    b.w().write<Paint>(s.at(b, one))->green = 7;
    a.w().write<Paint>(made.front())->blue = 8;
    CHECK(s.forest.until([&] { return s.painted(one, {int32_t(made.size() / 2), 7, 1}) && s.painted(made.front(), {0, 1, 8}); }));
    CHECK(b.m.sync->repairs() == 0);
}

TEST_CASE("sync: sharing: an entity deleted on one iPad is gone from all with what is under it, also when another iPad changed it, or put something under it, at the same moment") {
    Shared s(3);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    for (const bool deleted_last : {false, true}) {
        CAPTURE(deleted_last);
        const Id box = s.make(a, Paint{1, 1, 1}), inside = s.make(b, Paint{2, 2, 2}, s.at(b, box)), other = s.make(a, Paint{3, 3, 3});
        const Id under_other = s.make(a, Paint{5, 5, 5}, other);
        const std::vector<Id> boxes = s.all_of(box), insides = s.all_of(inside), others = s.all_of(other);
        a.w().destroy(box);
        b.w().write<Paint>(s.at(b, inside))->red = 20;
        const Id late = b.w().create(s.at(b, box));
        b.w().set(late, Paint{4, 4, 4});
        // Moved into what the other one deletes, it goes with it.
        REQUIRE(b.w().set_parent(s.at(b, other), s.at(b, box)));
        // Which of the two arrives first.
        if (deleted_last) {
            REQUIRE(s.until_among({&b}, [&] { return s.w().alive(late) && s.w().parent(other) == box; }));
        } else {
            REQUIRE(s.until_among({&a}, [&] { return !s.w().alive(boxes[1]); }));
        }
        CHECK(s.forest.until([&] { return s.nowhere(boxes) && s.nowhere(insides) && s.nowhere({late}) && (!deleted_last || s.nowhere(others)); }));
        s.settle();
        CHECK(s.nowhere(boxes));
        CHECK(s.nowhere(insides));
        CHECK(s.nowhere({late}));
        // What was moved into a place that was gone already stays where it was, with what is under it.
        CHECK(s.painted(under_other, {5, 5, 5}) == !deleted_last);
        size_t left = 0;
        s.w().query<const Paint>().each([&](Id, const Paint& p) { left += p.red == 4; });
        CHECK(left == 0);
    }
}

TEST_CASE("sync: sharing: however often the hash check runs, it finds nothing to repair while one iPad deletes what another moves something into") {
    for (const uint32_t every : {2u, 3u, 5u, 13u}) {
        CAPTURE(every);
        Start options;
        options.sync.timing.summary_every = every;
        Shared s(3, std::move(options));
        Pad& a = s.pad(0);
        Pad& b = s.pad(1);
        for (int time = 0; time < 10; ++time) {
            CAPTURE(time);
            const Id box = s.make(a, Paint{1, 1, 1}), inside = s.make(b, Paint{2, 2, 2}, s.at(b, box)), other = s.make(a, Paint{3, 3, 3});
            const std::vector<Id> boxes = s.all_of(box), others = s.all_of(other);
            // The check is at another point of its round each time.
            s.forest.run(time % int(every));
            a.w().destroy(box);
            b.w().write<Paint>(s.at(b, inside))->red = 20;
            REQUIRE(b.w().set_parent(s.at(b, other), s.at(b, box)));
            REQUIRE(s.until_among({&b}, [&] { return s.w().parent(other) == box; }));
            REQUIRE(s.forest.until([&] { return s.nowhere(boxes) && s.nowhere(others); }));
            s.forest.run(int(4 * every));
            for (const auto& p : s.pads) REQUIRE(p->m.sync->repairs() == 0);
        }
        s.settle();
    }
}

TEST_CASE("sync: sharing: what an iPad moves into something and deletes with it in one step is gone from all") {
    Shared s(2);
    World& w = s.pad(0).w();
    const Id inner = s.make(s.pad(0), Paint{1, 1, 1}), box = s.make(s.pad(0), Paint{2, 2, 2}), other = s.make(s.pad(0), Paint{3, 3, 3});
    const std::vector<Id> inners = s.all_of(inner), others = s.all_of(other);
    REQUIRE(w.set_parent(inner, box));
    REQUIRE(w.set_parent(other, inner));
    w.destroy(box);
    CHECK(s.forest.until([&] { return s.nowhere(inners) && s.nowhere(others); }));
    s.settle();
    CHECK(s.nowhere(others));
}

TEST_CASE("sync: sharing: what an iPad deletes goes with all it had in it, also with what another moves out at that moment") {
    Shared s(2);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id box = s.make(a, Paint{1, 1, 1}), shelf = s.make(a, Paint{2, 2, 2}, box), inner = s.make(a, Paint{3, 3, 3}, shelf), deep = s.make(a, Paint{4, 4, 4}, inner);
    std::vector<Id> all;
    for (Id id : {box, shelf, inner, deep})
        for (Id there : s.all_of(id)) all.push_back(there);
    const Id box_b = s.at(b, box), inner_b = s.at(b, inner), deep_b = s.at(b, deep);
    REQUIRE(a.w().set_parent(deep, a.board));
    a.w().destroy(inner);
    REQUIRE(s.until_among({&a}, [&] { return s.w().parent(deep_b) == b.board && !s.w().alive(inner_b); }));
    // It arrives in the very step in which the other iPad deletes the box, with something new in what was moved out.
    Shared::travel();
    all.push_back(b.w().create(deep_b));
    b.w().set(all.back(), Paint{5, 5, 5});
    b.w().destroy(box_b);
    CHECK(s.forest.until([&] { return s.nowhere(all); }));
    s.settle();
}

TEST_CASE("sync: sharing: a delete the main node refuses gives back all it took, also what is somewhere else by then") {
    Shared s(2);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id box = s.make(a, Paint{1, 1, 1}), inner = s.make(a, Paint{2, 2, 2}, box), other = s.make(a, Paint{3, 3, 3}), shelf = s.make(a, Paint{4, 4, 4});
    const Id box_b = s.at(b, box), inner_b = s.at(b, inner), other_b = s.at(b, other), shelf_b = s.at(b, shelf);
    b.m.stack->pause();
    Shared::in_a_step(b.w(), [&](World& w) { w.destroy(box_b); });
    Shared::in_a_step(b.w(), [&](World& w) { w.set_parent(other_b, shelf_b); });
    REQUIRE(a.w().set_parent(other, box));
    REQUIRE(s.until_among({&a}, [&] { return s.w().parent(other_b) == box_b; }));
    s.w().write<Paint>(box_b)->red = 10;
    const Id made = s.w().create(box_b);
    s.w().set(made, Paint{5, 5, 5});
    REQUIRE(s.w().set_parent(inner_b, other_b));
    b.m.stack->unpause();
    CHECK(s.forest.until([&] { return s.painted(box, {10, 1, 1}) && s.painted(made, {5, 5, 5}) && s.painted(inner, {2, 2, 2}) && b.w().parent(other_b) == shelf_b; }));
    s.settle();
}

TEST_CASE("sync: sharing: what the main node changes in every step an iPad can erase: it goes from all and never shows again") {
    Shared s(3);
    World& w = s.w();
    Pad& b = s.pad(1);
    const Id ball = s.make(s.pad(0), Paint{1, 1, 1}), left = s.make(s.pad(0), Paint{2, 2, 2}), right = s.make(s.pad(0), Paint{3, 3, 3});
    const std::vector<Id> balls = s.all_of(ball);
    std::function<void(World&)> play;
    dv::Author by;
    SUBCASE("a system moves it") {
        play = [&](World& world) { world.write<Placement>(ball)->pos.x += 1; };
    }
    SUBCASE("an agent's system sets a value") {
        by = {dv::kLocalDevice, kAgent};
        play = [&](World& world) { world.write<Paint>(ball)->red += 1; };
    }
    SUBCASE("a system puts it into one group after the other") {
        play = [&](World& world) { world.set_parent(ball, world.parent(ball) == left ? right : left); };
    }
    SUBCASE("a system gives it a component and takes it off") {
        play = [&](World& world) {
            if (world.has<Link>(ball)) world.remove<Link>(ball);
            else world.set(ball, Link{left});
        };
    }
    w.system("test.play", [&](World& world) {
        if (world.alive(ball)) play(world);
    }, by);
    s.forest.run(20);
    // A step of the main node that the iPad has not heard of when it erases the ball.
    w.step();
    REQUIRE(b.w().destroy(balls[1]));
    bool back = false;
    const auto gone = [&] {
        back = back || b.w().alive(balls[1]);
        return s.nowhere(balls);
    };
    REQUIRE(s.forest.until(gone));
    for (int i = 0; i < 60; ++i) {
        s.forest.run(1);
        back = back || !gone();
    }
    CHECK_FALSE(back);
    s.settle();
}

TEST_CASE("sync: sharing: what the main node makes in a group or moves into it as an iPad erases the group keeps the group with all in it, on every iPad") {
    Shared s(3);
    World& w = s.w();
    Pad& b = s.pad(1);
    const Id group = s.make(s.pad(0), Paint{1, 1, 1}), inside = s.make(s.pad(0), Paint{2, 2, 2}, group), other = s.make(s.pad(0), Paint{3, 3, 3});
    const Id group_b = s.at(b, group);
    Id put;
    SUBCASE("made there") {
        Shared::in_a_step(w, [&](World& world) {
            put = world.create(inside);
            world.set(put, Paint{3, 3, 3});
        });
    }
    SUBCASE("moved there") {
        put = other;
        Shared::in_a_step(w, [&](World& world) { world.set_parent(put, inside); });
    }
    REQUIRE(b.w().destroy(group_b));
    CHECK(s.forest.until([&] { return s.painted(group, {1, 1, 1}) && s.painted(inside, {2, 2, 2}) && s.painted(put, {3, 3, 3}); }));
    CHECK(w.parent(put) == inside);
    CHECK(w.parent(inside) == group);
    s.settle();
}

TEST_CASE("sync: sharing: an entity two iPads moved at once stays where the last one put it when the other's place comes free") {
    Shared s(2);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id box = s.make(a, Paint{1, 1, 1}), shelf = s.make(a, Paint{2, 2, 2}), other = s.make(a, Paint{3, 3, 3});
    const Id box_b = s.at(b, box), shelf_b = s.at(b, shelf), other_b = s.at(b, other);
    REQUIRE(a.w().set_parent(box, other));
    REQUIRE(s.until_among({&a}, [&] { return s.w().parent(box_b) == other_b; }));
    Shared::travel();
    REQUIRE(b.w().set_parent(box_b, shelf_b));
    REQUIRE(b.w().set_parent(other_b, box_b));
    REQUIRE(s.forest.until([&] { return a.w().parent(box) == shelf && a.w().parent(other) == box; }));
    s.forest.run(10);
    REQUIRE(a.w().set_parent(other, a.board));
    REQUIRE(s.forest.until([&] { return b.w().parent(other_b) == b.board; }));
    s.settle();
    CHECK(b.w().parent(box_b) == shelf_b);
}

TEST_CASE("sync: sharing: what one iPad takes out of something it deletes stays on another that had moved its new place into it") {
    Shared s(2);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id old = s.make(a, Paint{1, 1, 1}), other = s.make(a, Paint{2, 2, 2}, old), inner = s.make(a, Paint{3, 3, 3}, other), box = s.make(a, Paint{4, 4, 4});
    const Id old_b = s.at(b, old), inner_b = s.at(b, inner), box_b = s.at(b, box);
    Shared::in_a_step(a.w(), [&](World& w) {
        w.set_parent(other, box);
        w.destroy(old);
    });
    REQUIRE(s.until_among({&a}, [&] { return !s.w().alive(old_b); }));
    Shared::travel();
    REQUIRE(b.w().set_parent(box_b, inner_b));
    REQUIRE(s.forest.until([&] { return !b.w().alive(old_b); }));
    CHECK(s.forest.until([&] { return s.painted(other, {2, 2, 2}) && s.painted(inner, {3, 3, 3}) && s.painted(box, {4, 4, 4}); }));
    s.settle();
}

TEST_CASE("sync: sharing: what an iPad made is not lost when another moves its place into something it had deleted") {
    Shared s(2);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id box = s.make(a, Paint{1, 1, 1}), shelf = s.make(a, Paint{2, 2, 2}), drawer = s.make(a, Paint{3, 3, 3}, shelf), toy = s.make(a, Paint{4, 4, 4});
    const Id box_b = s.at(b, box), drawer_b = s.at(b, drawer), toy_b = s.at(b, toy);
    Shared::in_a_step(a.w(), [&](World& w) {
        w.set_parent(shelf, box);
        w.destroy(drawer);
    });
    REQUIRE(s.until_among({&a}, [&] { return !s.w().alive(drawer_b); }));
    Shared::travel();
    REQUIRE(b.w().set_parent(toy_b, drawer_b));
    const Id made = b.w().create(toy_b);
    b.w().set(made, Paint{5, 5, 5});
    b.w().destroy(box_b);
    CHECK(s.forest.until([&] { return s.painted(toy, {4, 4, 4}) && s.painted(made, {5, 5, 5}) && !a.w().alive(box); }));
    s.settle();
    CHECK(s.painted(made, {5, 5, 5}));
}

TEST_CASE("sync: sharing: an entity moved under another moves on every iPad, and when two iPads move it at the same moment it ends in one place") {
    Shared s(3);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id left = s.make(a, Paint{1, 0, 0}), right = s.make(b, Paint{2, 0, 0}), box = s.make(a, Paint{3, 0, 0});
    const auto under = [&](Id parent) {
        return std::all_of(s.pads.begin(), s.pads.end(), [&](const auto& p) {
            return s.w().parent(s.at(*p, box)) == s.at(*p, parent) && p->w().parent(s.at(*p, box)) == s.at(*p, parent);
        });
    };
    REQUIRE(a.w().set_parent(box, left));
    CHECK(s.forest.until([&] { return under(left); }));

    REQUIRE(a.w().set_parent(box, a.board));
    REQUIRE(b.w().set_parent(s.at(b, box), s.at(b, right)));
    REQUIRE(s.until_among({&a}, [&] { return s.w().parent(s.at(b, box)) == b.board; }));
    CHECK(s.forest.until([&] { return under(right); }));
    s.settle();
    CHECK(under(right));

    // Each into the other: whichever arrives first, all agree.
    REQUIRE(a.w().set_parent(left, s.at(a, right)));
    REQUIRE(b.w().set_parent(s.at(b, right), s.at(b, left)));
    s.settle();
    CHECK(s.w().parent(left) != s.w().parent(s.at(a, right)));
}

TEST_CASE("sync: sharing: of things that are moved into each other on two iPads in one step, the last move counts on both") {
    Shared s(2);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id around = s.make(a, Paint{1, 0, 0}), left = s.make(a, Paint{2, 0, 0}, around), right = s.make(a, Paint{3, 0, 0});
    const Id left_there = s.at(b, left), right_there = s.at(b, right);
    bool three = false;
    SUBCASE("one on each") {}
    SUBCASE("on the first also what held one of them") { three = true; }
    Shared::in_a_step(s.w(), [&](World& w) {
        CHECK(w.set_parent(left, right));
        if (three) CHECK(w.set_parent(around, left));
        CHECK(w.set_parent(right_there, left_there));
    });
    s.settle();
    CHECK(s.w().parent(right) == left);
    CHECK(s.w().parent(left) == around);
    CHECK(s.w().parent(around) == a.board);
}

TEST_CASE("sync: sharing: a full board is copied for a second iPad in pieces, and what changes on it meanwhile is the same on both") {
    const int32_t many = 6000;
    Start small;
    small.sync.piece = 200;
    Shared s(1, std::move(small));
    Pad& a = s.pad(0);
    std::vector<Id> made;
    for (int32_t i = 0; i < many; ++i) {
        made.push_back(s.w().create(i % 10 ? made[size_t(i - i % 10)] : a.board));
        s.w().set(made.back(), Paint{i, 1, 1});
    }
    const auto count = [](World& w) {
        size_t n = 0;
        w.query<const Paint>().each([&](Id, const Paint&) { ++n; });
        return n;
    };
    REQUIRE(s.forest.until([&] { return count(a.w()) == size_t(many); }, 4 * kJoinMs));

    size_t had = count(s.w()), most = 0;
    const auto grown = [&] {
        const size_t now = count(s.w());
        most = std::max(most, now - std::min(now, had));
        return had = now;
    };
    // Its copies come 100 a step.
    s.pads.push_back(std::make_unique<Pad>(kNames[1], s.main, Start{}));
    Pad& b = s.pad(1);
    s.forest.machines.push_back(&b.m);
    REQUIRE(s.forest.until([&] { return grown() > size_t(many) + 1000; }, 4 * kJoinMs));
    REQUIRE(had < size_t(many) + 1500);

    // Mostly of what is copied last.
    const auto last = [&](int n) { return made[made.size() - 1 - size_t(n) * 10]; };
    World &w = s.w(), &aw = a.w();
    aw.write<Paint>(last(0))->green = 7;
    aw.destroy(last(1));
    aw.destroy(made[made.size() - 30]);
    REQUIRE(aw.set_parent(last(3), made[0]));
    REQUIRE(aw.set_parent(made[1], made[made.size() - 50]));
    aw.set(made[2], Link{last(5)});
    const Id drawn = aw.create(made[made.size() - 70]);
    aw.set(drawn, Paint{1, 2, 3});
    w.set(last(8), Paint{4, 5, 6});
    share::keep_own(w, last(9));
    REQUIRE(s.forest.until([&] {
        grown();
        return w.alive(drawn) && !w.alive(last(1));
    }));
    REQUIRE(had < size_t(many) * 2 - 1000);
    b.machine = s.forest.element(b.m);
    REQUIRE(b.machine);
    REQUIRE(s.forest.until([&] {
        grown();
        return (b.board = machines::own_board(b.w())) && s.painted(last(0), {many - 1, 7, 1}) && s.painted(last(6), {many - 61, 1, 1});
    }));
    CHECK(most <= 150);
    CHECK_FALSE(s.at(b, last(9)));
    REQUIRE(aw.alive(last(9)));
    w.destroy(last(9));
    s.settle(4 * kJoinMs);
    CHECK(count(w) == count(aw) * 2);
}

TEST_CASE("sync: sharing: what is drawn on an iPad while a full board still comes lies on top of all that was there") {
    const size_t many = 10000;
    Start small;
    small.sync.piece = 200;
    Shared s(1, std::move(small));
    World& w = s.w();
    const Id board = s.pad(0).board;
    size_t opens = 1;
    bool at_once = false;
    SUBCASE("the iPad opens its own board again") { opens = 0; }
    SUBCASE("the iPad is new, and gets a copy of another one's board") {}
    SUBCASE("it is new and asks to join before its board is made") { at_once = true; }
    if (!opens) {
        s.forest.machines.clear();
        s.pads.clear();
    }
    for (size_t i = 0; i < many; ++i) w.create(board, Placement{});
    s.forest.run(5);

    s.pads.push_back(std::make_unique<Pad>(kNames[opens], s.main, Start{}));
    Pad& b = *s.pads.back();
    s.forest.machines.push_back(&b.m);
    if (at_once) {
        const auto connected = [&] {
            b.w().step();
            return b.m.network->epoch(b.m.network->main_link()) != 0;
        };
        REQUIRE(wait_until(connected, kJoinMs));
        Shared::travel();
    }
    REQUIRE(s.forest.until([&] { return bool(b.board = machines::own_board(b.w())); }));
    b.machine = s.forest.element(b.m);
    REQUIRE(b.w().kids(b.board).size() < many / 2);
    const Id drawn = b.w().create(b.board, Placement{});
    REQUIRE(s.forest.until([&] { return w.alive(drawn) && b.w().kids(b.board).size() == many + 1; }, 4 * kJoinMs));
    s.settle(4 * kJoinMs);
    for (const auto& p : s.pads)
        for (World* world : {&w, &p->w()}) {
            Id top;
            dv::order::children(*world, p->board, [&](Id id) { top = id; });
            CHECK(original(w, top) == drawn);
        }
}

// An iPad that has the group and what stands beside it, and gets five a step of the two thousand in the group; the others have all of it.
struct Filling {
    Shared s;
    Pad& a = s.pad(0);
    const Id group = s.make(a, {1, 1, 1}), beside = s.make(a, {2, 2, 2});
    // The one that comes last, what is in it, and what is in that.
    Id last, in_it, deep;
    Pad* b = nullptr;

    explicit Filling(int others = 1) : s(others, pieces()) {
        for (int i = 0; i < 500; ++i) last = a.w().create(group);
        in_it = a.w().create(last);
        deep = a.w().create(in_it);
        REQUIRE(s.forest.until([&] { return s.w().alive(deep); }));
        s.pads.push_back(std::make_unique<Pad>(kNames[size_t(others)], s.main, Start{}));
        b = &s.pad(size_t(others));
        s.forest.machines.push_back(&b->m);
        REQUIRE(s.forest.until([&] {
            b->machine = s.forest.element(b->m);
            return b->machine && has(group) && has(beside);
        }));
        b->board = machines::own_board(b->w());
        REQUIRE_FALSE(s.at(*b, last));
    }
    static Start pieces() {
        Start start;
        start.sync.piece = 10;
        return start;
    }
    bool has(Id id) {
        const Id there = s.at(*b, id);
        return there && b->w().alive(there);
    }
    // The iPad gets that at once.
    void name_last() {
        Shared::in_a_step(s.w(), [&](World& w) { w.set(beside, Link{last}); });
        REQUIRE(s.at(*b, last));
    }
};

TEST_CASE("sync: sharing: an iPad whose copy of the board was half made when the main node went away gets the rest once that is back") {
    int others = 1;
    SUBCASE("with one other iPad") {}
    SUBCASE("with two") { others = 2; }
    Filling f(others);
    f.s.start_again();
    REQUIRE_FALSE(f.s.at(*f.b, f.last));
    CHECK(f.s.forest.until([&] { return f.has(f.deep); }, 4 * kJoinMs));
    f.s.settle(4 * kJoinMs);
}

TEST_CASE("sync: sharing: an iPad that still gets the board can erase something although the main node just named what the iPad lacks of it") {
    Filling f;
    f.name_last();
    const Id there = f.s.at(*f.b, f.group);
    f.b->w().destroy(there);
    CHECK(f.s.forest.until([&] { return !f.s.w().alive(f.group) && !f.a.w().alive(f.group) && !f.s.w().alive(there); }));
    CHECK_FALSE(f.b->w().alive(there));
    f.s.settle();
}

TEST_CASE("sync: sharing: what an iPad moves before it has all that is in it gets the rest where it stands then") {
    int others = 1;
    SUBCASE("with one other iPad") {}
    SUBCASE("with two, of which each has all of it") { others = 2; }
    Filling f(others);
    // Something new comes at once, with what it is in.
    f.a.w().create(f.in_it);
    REQUIRE(f.s.forest.until([&] { return f.has(f.in_it); }));
    REQUIRE_FALSE(f.s.at(*f.b, f.deep));
    REQUIRE(f.b->w().set_parent(f.s.at(*f.b, f.in_it), f.b->board));
    f.s.settle();
    CHECK(f.s.w().parent(f.in_it) == f.a.board);
    CHECK(f.has(f.deep));
}

TEST_CASE("sync: sharing: what one iPad moves into something as another one deletes that, not having all of it yet, stays where it was") {
    Filling f;
    // Both reach the main node in one step.
    f.b->w().destroy(f.s.at(*f.b, f.group));
    f.b->w().step();
    Shared::travel();
    REQUIRE(f.a.w().set_parent(f.beside, f.last));
    f.a.w().step();
    Shared::travel();
    f.s.settle();
    CHECK_FALSE(f.s.w().alive(f.last));
    REQUIRE(f.a.w().alive(f.beside));
    CHECK(f.s.w().parent(f.beside) == f.a.board);
}

TEST_CASE("sync: sharing: an iPad that still gets the board gets nothing twice when much is made and moved in one step") {
    Filling f(2);
    World& w = f.a.w();
    const Id made = w.create(f.a.board);
    REQUIRE(w.set_parent(f.last, made));
    w.create(f.last);
    w.create(f.last);
    REQUIRE(f.s.forest.until([&] { return bool(f.s.at(*f.b, made)); }));
    CHECK(f.s.w().kids(f.s.at(*f.b, made)).size() == 1);
    f.s.settle();
}

TEST_CASE("sync: sharing: a component that names another entity of the board names each iPad's own copy of it") {
    Shared s(3);
    Pad& b = s.pad(1);
    const Id target = s.make(s.pad(0), Paint{1, 1, 1});
    const Id from = b.w().create(b.board);
    b.w().set(from, Link{s.at(b, target)});
    CHECK(s.forest.until([&] {
        return std::all_of(s.pads.begin(), s.pads.end(), [&](const auto& p) {
            const Id there = s.at(*p, from);
            const Link* link = there && p->w().alive(there) ? p->w().template get<Link>(there) : nullptr;
            return link && link->to == s.at(*p, target);
        });
    }));
    s.settle();
}

TEST_CASE("sync: sharing: a component kept from one iPad, and an entity kept for one, differ there and nowhere else") {
    Shared s(3);
    World& w = s.w();
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id box = draggable(s);
    const Id there = s.at(b, box);
    const std::array<dv::TypeId, 1> own{w.type<input::Draggable>()};
    share::keep_own(w, there, own);
    w.remove<input::Draggable>(there);
    REQUIRE(s.forest.until([&] { return !b.w().has<input::Draggable>(there); }));
    input::Draggable sideways;
    sideways.axes = input::kAxisX;
    a.w().set(box, sideways);
    a.w().write<Paint>(box)->red = 6;
    CHECK(s.forest.until([&] { return s.painted(box, {6, 1, 1}); }));
    s.forest.run(30);
    CHECK_FALSE(b.w().has<input::Draggable>(there));
    CHECK_FALSE(w.has<input::Draggable>(there));
    REQUIRE(s.pad(2).w().has<input::Draggable>(s.at(s.pad(2), box)));
    CHECK(s.pad(2).w().get<input::Draggable>(s.at(s.pad(2), box))->axes == input::kAxisX);

    // Made for one iPad only.
    const Id only = w.create(a.board);
    w.set(only, Paint{7, 7, 7});
    share::keep_own(w, only);
    const Id inside = w.create(only);
    w.set(inside, Paint{8, 8, 8});
    REQUIRE(s.forest.until([&] { return Shared::paint_of(a.w(), inside) == Paint{8, 8, 8}; }));
    s.forest.run(30);
    CHECK_FALSE(s.at(b, only));
    CHECK_FALSE(s.at(b, inside));
    size_t painted = 0;
    b.w().query<const Paint>().each([&](Id, const Paint& p) { painted += p.red == 7 || p.red == 8; });
    CHECK(painted == 0);

    // Taken from one iPad, the others keep it and go on sharing it.
    share::keep_own(w, there);
    w.destroy(there);
    CHECK(s.forest.until([&] { return !b.w().alive(there); }));
    a.w().write<Paint>(box)->green = 9;
    CHECK(s.forest.until([&] { return Shared::paint_of(s.pad(2).w(), s.at(s.pad(2), box)) == Paint{6, 9, 1}; }));
    CHECK(Shared::paint_of(a.w(), box) == Paint{6, 9, 1});
    s.forest.run(30);
    CHECK_FALSE(s.at(b, box));
}

TEST_CASE("sync: sharing: why one iPad can't draw an entity is said there, and on no other") {
    Shared s(2);
    Pad& a = s.pad(0);
    Pad& b = s.pad(1);
    const Id box = draggable(s), there = s.at(b, box);
    a.w().set(box, dv::RenderFailure{0, "this iPad decodes no more videos at once"});
    a.w().write<Paint>(box)->red = 6;
    REQUIRE(s.forest.until([&] { return s.painted(box, {6, 1, 1}) && s.w().has<dv::RenderFailure>(box); }));
    s.forest.run(30);
    CHECK_FALSE(b.w().has<dv::RenderFailure>(there));
    b.w().set(there, dv::RenderFailure{0, "its file is damaged"});
    b.w().write<Paint>(there)->red = 7;
    REQUIRE(s.forest.until([&] { return s.painted(box, {7, 1, 1}) && s.w().has<dv::RenderFailure>(there); }));
    s.forest.run(30);
    CHECK(std::string_view(a.w().get<dv::RenderFailure>(box)->why).starts_with("this iPad"));
    a.w().remove<dv::RenderFailure>(box);
    s.forest.run(30);
    CHECK(b.w().has<dv::RenderFailure>(there));
}

TEST_CASE("sync: sharing: an iPad's view, camera, parts and connections stay its own") {
    Shared s(3);
    Pad& a = s.pad(0);
    const Id view = a.w().create(a.machine);
    a.w().set(view, dv::ViewState{});
    REQUIRE(s.forest.until([&] { return s.w().has<dv::ViewState>(view); }));
    s.forest.run(20);
    const auto parts = [&](const Pad& p) {
        size_t n = 0;
        s.w().children(p.machine, [&](Id) { ++n; });
        return n;
    };
    const size_t before = parts(s.pad(1));
    for (int i = 1; i <= 30; ++i) {
        a.w().write<dv::ViewState>(view)->camera.x = i;
        s.forest.run(1);
    }
    REQUIRE(s.forest.until([&] { return s.w().get<dv::ViewState>(view)->camera.x == 30; }));
    s.forest.run(20);
    CHECK_FALSE(s.at(s.pad(1), view));
    CHECK(parts(s.pad(1)) == before);
    size_t views = 0;
    s.w().query<const dv::ViewState>().each([&](Id, const dv::ViewState&) { ++views; });
    CHECK(views == 1);
}

TEST_CASE("sync: sharing: what agents' code makes in one iPad's tree appears on all, and each change's author stays with its copies") {
    Shared s(3);
    World& w = s.w();
    Pad& a = s.pad(0);
    std::map<uint64_t, std::vector<dv::Author>> by;
    w.system(World::Phase::Publish, "test.authors", [&](World& world) {
        for (const dv::Change& c : world.step_changes())
            if (c.type == world.type<Paint>()) by[c.id.v].push_back(c.author);
    });
    Id made;
    w.system("test.agent", [&](World& world) {
        made = world.create(a.board);
        world.set(made, Paint{1, 1, 1});
    }, dv::once(), dv::Author{dv::kLocalDevice, kAgent});
    REQUIRE(s.forest.until([&] { return made && s.painted(made, {1, 1, 1}); }));
    for (const Id id : s.all_of(made)) {
        REQUIRE_FALSE(by[id.v].empty());
        CHECK(by[id.v].back().agent == kAgent);
    }

    s.pad(2).w().write<Paint>(s.at(s.pad(2), made))->red = 2;
    REQUIRE(s.forest.until([&] { return s.painted(made, {2, 1, 1}); }));
    for (const Id id : s.all_of(made)) CHECK(by[id.v].back() == dv::Author{s.pad(2).machine.device(), dv::sync::kSyncAgent});
    s.settle();
}

TEST_CASE("sync: sharing: a tap on a button of agents' code reaches it from every iPad, once, and says which iPad it was") {
    Shared s(3);
    const Wiring wires(s);
    World& w = s.w();
    const Id button = button_on(w, s.pad(0).board);
    std::vector<Id> tapped, from, heard;
    w.on<Tap>(button, "test.button", [&](World& world, Id, const Tap& tap) { from.push_back(machines::machine_of(world, tap.viewer)); });
    w.on<Tap>([&](World&, Id id, const Tap&) { heard.push_back(id); });
    REQUIRE(s.forest.until([&] { return s.everywhere(button, [](World& world, Id id) { return world.has<dv::SendTo<Tap>>(id); }); }));
    for (const auto& p : s.pads) {
        const Id view = p->w().create(p->machine);
        REQUIRE(s.forest.until([&] { return w.alive(view); }));
        p->w().emit(s.at(*p, button), Tap{0, view, {}});
        tapped.push_back(p->machine);
        CHECK(s.forest.until([&] { return from.size() == tapped.size(); }));
        s.forest.run(20);
    }
    CHECK(from == tapped);
    CHECK(heard == std::vector<Id>(3, button));
}

TEST_CASE("sync: sharing: a tap on what one iPad has for itself, or on a copy whose original is gone, is heard on the entity that was tapped") {
    Shared s(3);
    const Wiring wires(s);
    World& w = s.w();
    Pad &b = s.pad(1), &c = s.pad(2);
    const Id button = button_on(w, s.pad(0).board), only = button_on(w, b.board);
    share::keep_own(w, only);
    REQUIRE(s.forest.until([&] { return s.everywhere(button, [](World& world, Id id) { return world.has<dv::SendTo<Tap>>(id); }) && b.w().has<dv::SendTo<Tap>>(only); }));
    const std::vector<Id> buttons = s.all_of(button);
    std::vector<Id> heard;
    w.on<Tap>([&](World&, Id id, const Tap&) { heard.push_back(id); });
    const auto tapped = [&](Pad& p, Id id) {
        heard.clear();
        p.w().emit(id, Tap{});
        CHECK(s.until_among({&b, &c}, [&] { return !heard.empty(); }));
        return heard;
    };
    CHECK(tapped(b, only) == std::vector<Id>{only});
    share::keep_own(w, buttons[1]);
    CHECK(tapped(b, buttons[1]) == std::vector<Id>{buttons[1]});
    CHECK(tapped(c, buttons[2]) == std::vector<Id>{button});
    // The iPad the button was made for is taken off the board.
    REQUIRE(w.destroy(s.pad(0).machine));
    REQUIRE(s.until_among({&b, &c}, [&] { return !w.alive(button); }));
    CHECK(tapped(c, buttons[2]) == std::vector<Id>{buttons[2]});
}

TEST_CASE("sync: sharing: with one iPad nothing is copied, and dv.share is a system code can replace") {
    Shared s(1);
    Pad& a = s.pad(0);
    const Id alone = s.make(a, Paint{1, 1, 1});
    size_t copies = 0;
    s.w().query<const share::Copy>().each([&](Id, const share::Copy&) { ++copies; });
    CHECK(copies == 0);

    Pad& b = s.add(kNames[1]);
    REQUIRE(s.forest.until([&] { return s.painted(alone, {1, 1, 1}); }));
    REQUIRE(s.w().has_system("dv.share"));
    s.w().replace_system("dv.share", [](World&) {});
    const Id unshared = a.w().create(a.board);
    a.w().set(unshared, Paint{2, 2, 2});
    REQUIRE(s.forest.until([&] { return Shared::paint_of(s.w(), unshared) == Paint{2, 2, 2}; }));
    s.forest.run(30);
    CHECK_FALSE(s.at(b, unshared));
}

TEST_CASE("sync: sharing: what was made and deleted while dv.share was off is the same on every iPad once it is on again") {
    Shared s(2);
    Pad &a = s.pad(0), &b = s.pad(1);
    const Id group = s.make(a, Paint{1, 1, 1});
    const Id inside = s.make(b, Paint{2, 2, 2}, s.at(b, group));
    const Id taken_out = s.make(a, Paint{3, 3, 3}, group);
    const std::vector<Id> gone = s.all_of(group), gone_with_it = s.all_of(inside);
    const Id kept = s.make(a, Paint{8, 8, 8});
    share::keep_own(s.w(), s.at(b, kept));

    s.w().enable_system("dv.share", false);
    const Id by_a = a.w().create(a.board);
    a.w().set(by_a, Paint{4, 4, 4});
    const Id by_b = b.w().create(b.board);
    b.w().set(by_b, Paint{5, 5, 5});
    a.w().set_parent(taken_out, by_a);
    a.w().destroy(group);
    REQUIRE(s.forest.until([&] { return Shared::paint_of(s.w(), by_a) && Shared::paint_of(s.w(), by_b) && !s.w().alive(group); }));
    CHECK_FALSE(s.at(b, by_a));
    CHECK(s.w().alive(s.at(b, group)));

    s.w().enable_system("dv.share", true);
    CHECK(s.forest.until([&] { return s.painted(by_a, {4, 4, 4}) && s.painted(by_b, {5, 5, 5}); }));
    CHECK(s.forest.until([&] { return s.nowhere(gone) && s.nowhere(gone_with_it); }));
    CHECK(s.painted(taken_out, {3, 3, 3}));
    a.w().write<Paint>(by_a)->red = 6;
    const Id child = a.w().create(by_a);
    a.w().set(child, Paint{7, 7, 7});
    CHECK(s.forest.until([&] { return s.painted(by_a, {6, 4, 4}) && s.painted(child, {7, 7, 7}); }));
    CHECK(s.w().kids(a.board).size() == s.w().kids(b.board).size());
    s.w().remove<share::NotShared>(s.at(b, kept));
    s.settle();
}

TEST_CASE("sync: sharing: where code has put something else in the place of dv.share each iPad's board stays its own, also when the main node starts again") {
    const auto apart = [](World& w) { w.replace_system("dv.share", [](World&) {}); };
    Shared s(1);
    apart(s.w());
    s.add(kNames[1]);
    std::vector<Id> drawn;
    for (const auto& p : s.pads) drawn.push_back(p->w().create(p->board));
    REQUIRE(s.forest.until([&] { return s.w().alive(drawn[0]) && s.w().alive(drawn[1]); }));
    s.start_again(apart);
    for (int i = 0; i < 5; ++i) s.w().step();
    size_t copies = 0;
    s.w().query<const share::Copy>().each([&](Id, const share::Copy&) { ++copies; });
    CHECK(copies == 0);
    for (size_t i = 0; i < s.pads.size(); ++i) {
        CHECK(s.w().kids(s.pad(i).board).size() == 1);
        CHECK(s.w().parent(drawn[i]) == s.pad(i).board);
    }
}

TEST_CASE("sync: sharing: after the main node starts again from its save the iPads' trees are still copies of each other, and what was kept from one iPad stays away") {
    ScratchDir dir;
    std::string address;
    Machine main = main_node("share-main", Start{.tune = kDropsSoon});
    std::unique_ptr<dv::board::Library> library;
    std::array<std::unique_ptr<Pad>, 2> pads;
    Id box, there, kept, taken;
    {
        dv::save::Saver saver(*main.world, dir.path, 5);
        library = std::make_unique<dv::board::Library>(*main.world);
        library->open();
        main.world->type<Paint>();
        address = address_of(*main.stack);
        Forest forest{main, {}};
        for (size_t i = 0; i < pads.size(); ++i) {
            pads[i] = std::make_unique<Pad>(kNames[i], main, Start{.tune = kDropsSoon});
            forest.machines.push_back(&pads[i]->m);
            pads[i]->machine = join(forest, pads[i]->m);
            REQUIRE(forest.until([&] { return bool(pads[i]->board = machines::own_board(pads[i]->w())); }));
        }
        World& a = pads[0]->w();
        box = a.create(pads[0]->board);
        a.set(box, Paint{1, 1, 1});
        taken = a.create(pads[0]->board);
        a.set(taken, Paint{2, 2, 2});
        const auto at_b = [&](Id id) { return share::in_tree(*main.world, id, pads[1]->machine); };
        REQUIRE(forest.until([&] { return at_b(box) && at_b(taken) && pads[1]->w().alive(at_b(taken)); }));
        there = at_b(box);
        kept = at_b(taken);
        share::keep_own(*main.world, kept);
        main.world->destroy(kept);
        REQUIRE(forest.until([&] { return !pads[1]->w().alive(kept); }));
        forest.run(10);
        saver.flush();
        library.reset();
    }
    main.stop();

    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    Start again{.listen = address, .tune = kDropsSoon};
    again.world = std::move(loaded.world);
    main = main_node("share-main", std::move(again));
    library = std::make_unique<dv::board::Library>(*main.world);
    library->open();
    Forest forest{main, {&pads[0]->m, &pads[1]->m}};
    REQUIRE(forest.until([&] { return main.sync->joined(pads[0]->machine) && main.sync->joined(pads[1]->machine) && pads[0]->m.sync->joined() && pads[1]->m.sync->joined(); },
                         4 * kJoinMs));
    CHECK(share::in_tree(*main.world, box, pads[1]->machine) == there);
    pads[1]->w().write<Paint>(there)->green = 5;
    CHECK(forest.until([&] { return Shared::paint_of(pads[0]->w(), box) == Paint{1, 5, 1}; }));
    forest.run(30);
    CHECK_FALSE(share::in_tree(*main.world, taken, pads[1]->machine));
    CHECK(pads[0]->w().alive(taken));
}

// Three iPads and now and then the main node change the board at random, each iPad behind the others by its own time or away for a while.
class Play {
public:
    // With small pieces a fourth iPad joins in the middle of it, and gets the board a few entities a step.
    explicit Play(uint64_t seed, bool small_pieces = false) : rng_(seed), small_pieces_(small_pieces) {
        Start start = unaided();
        if (small_pieces) start.sync.piece = 6;
        shared_ = std::make_unique<Shared>(0, std::move(start));
        for (int i = 0; i < 3; ++i) add();
        shared_->w().system("test.play", [this](World& w) {
            if (playing_) roll(w);
            for (; due_; --due_) change(w, any_pad().board);
        });
        // Only what the main node made or moved somewhere keeps an iPad's delete from being taken.
        shared_->main.sync->on_judged = [this](const dv::sync::Judged& j) {
            if (j.kind != dv::sync::Msg::Destroy) return;
            if (j.why == dv::sync::Judged::Why::Tie && !put_.count({original(shared_->w(), j.overlap).v, j.overlap_step})) ++refused_wrongly_;
            if (j.why == dv::sync::Judged::Why::Taken && shared_->w().alive(j.id) && !erased_.count(j.id.v)) ++never_erased_;
        };
    }
    void run(int rounds) {
        for (int round = 0; round < rounds; ++round) {
            if (small_pieces_ && round == rounds / 2) add();
            for (const auto& p : shared_->pads)
                if (one_in(3)) change(p->w(), p->board);
            if (one_in(20)) ++due_;
            if (one_in(25)) {
                blocked_ = !blocked_;
                relays_[below(relays_.size())]->block(blocked_);
                if (!blocked_)
                    for (const auto& relay : relays_) relay->block(false);
            }
            if (one_in(60)) {
                if (away_) away_->unpause();
                away_ = away_ ? nullptr : any_pad().m.stack.get();
                if (away_) away_->pause();
            }
            if (one_in(2)) shared_->w().step();
            for (const auto& p : shared_->pads)
                if (one_in(2)) p->w().step();
            if (one_in(3)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (const auto& relay : relays_) relay->block(false);
        if (away_) away_->unpause();
        playing_ = false;
        shared_->settle(4 * kJoinMs);
    }
    int made() const { return made_; }
    int balls() const { return balls_; }
    int refused_wrongly() const { return refused_wrongly_; }
    int never_erased() const { return never_erased_; }

private:
    // Without the hash check, which would put right what the steps left different.
    static Start unaided() {
        Start start;
        start.tune = kDropsSoon;
        start.sync.timing.summary_every = 1000000;
        return start;
    }
    void add() {
        relays_.push_back(std::make_unique<UdpRelay>(address_of(*shared_->main.stack)));
        Start start = unaided();
        start.main_address = relays_.back()->address();
        shared_->add(kNames[shared_->pads.size()], std::move(start));
    }
    Pad& any_pad() { return shared_->pad(below(shared_->pads.size())); }
    size_t below(size_t n) { return size_t(rng_() % n); }
    bool one_in(size_t n) { return below(n) == 0; }

    // The main node changes one entity in every step, so whoever erases it has not heard of the last change.
    void roll(World& w) {
        if (!w.alive(ball_)) {
            ball_ = w.create(any_pad().board);
            put(w, ball_);
            ++balls_;
        }
        w.set(ball_, Paint{value(), value(), value()});
    }
    // The main node made the entity or moved it, in this step.
    void put(World& w, Id id) {
        if (&w == &shared_->w()) put_.emplace(original(w, id).v, w.step_number());
    }
    void erase(World& w, Id id) {
        std::vector<Id> below{id};
        for (size_t i = 0; i < below.size(); ++i) {
            erased_.insert(below[i].v);
            for (dv::Handle kid : w.kids(below[i])) below.push_back(kid.id);
        }
        w.destroy(id);
    }
    // One change in a world to something under this board.
    void change(World& w, Id board) {
        std::vector<Id> ids{board};
        for (size_t i = 0; i < ids.size(); ++i)
            for (dv::Handle kid : w.kids(ids[i])) ids.push_back(kid.id);
        const size_t what = below(20);
        if (ids.size() < 8 || what < 4) {
            const Id made = w.create(ids[below(ids.size())]);
            w.set(made, Paint{value(), value(), value()});
            put(w, made);
            ++made_;
            return;
        }
        const Id id = ids[1 + below(ids.size() - 1)];
        if (what < 13 && w.has<Paint>(id)) {
            const auto paint = w.write<Paint>(id);
            (one_in(3) ? paint->red : one_in(2) ? paint->green : paint->blue) = value();
        } else if (what < 15) {
            if (w.set_parent(id, ids[below(ids.size())])) put(w, id);
        } else if (what < 16) {
            const Id ball = share::in_tree(shared_->w(), ball_, w.parent(board));
            erase(w, one_in(2) && w.alive(ball) ? ball : id);
        } else if (what < 17) {
            w.remove<Paint>(id);
        } else if (what < 18) {
            w.set(id, Link{ids[below(ids.size())]});
        } else {
            w.set(id, Paint{value(), value(), value()});
        }
    }
    int32_t value() { return int32_t(below(1000)); }

    std::mt19937_64 rng_;
    bool small_pieces_ = false;
    std::unique_ptr<Shared> shared_;
    std::vector<std::unique_ptr<UdpRelay>> relays_;
    int due_ = 0, made_ = 0, balls_ = 0, refused_wrongly_ = 0, never_erased_ = 0;
    bool blocked_ = false, playing_ = true;
    Id ball_;
    // By original, and the step it was in.
    std::set<std::pair<uint64_t, uint64_t>> put_;
    // What stood in an iPad's tree, or on the main node, where and when it was erased there.
    std::set<uint64_t> erased_;
    QuicStack* away_ = nullptr;
};

// A long run sets the first seed and how many seconds to go on.
uint64_t number_of(const char* name, uint64_t fallback) {
    const char* text = std::getenv(name);
    return text ? std::strtoull(text, nullptr, 10) : fallback;
}

TEST_CASE("sync: sharing: random changes on three iPads and the main node, each late by its own time, end the same everywhere") {
    bool small_pieces = false;
    SUBCASE("three from the start") {}
    SUBCASE("a fourth joins meanwhile, and gets the board in small pieces") { small_pieces = true; }
    const uint64_t first = number_of("DV_SHARE_SEED", 1), last = first + (kSlowdown > 1 ? 3 : 19);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(number_of("DV_SHARE_SECONDS", 0));
    int games = 0, balls = 0;
    for (uint64_t seed = first; seed <= last || std::chrono::steady_clock::now() < end; ++seed) {
        CAPTURE(seed);
        Play play(seed, small_pieces);
        play.run(600);
        ++games;
        balls += play.balls();
        CHECK(play.made() > 50);
        CHECK(play.refused_wrongly() == 0);
        CHECK(play.never_erased() == 0);
    }
    // Erased often enough; how often in one game is chance.
    CHECK(balls > 3 * games);
}

} // namespace
} // namespace quic_test
