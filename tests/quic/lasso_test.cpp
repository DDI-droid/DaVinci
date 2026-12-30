// The lasso over real stacks: what the main node and a second iPad see of what the first one circles and moves.
#include <algorithm>
#include <cmath>
#include <memory>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/share.hpp"
#include "forest.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::Placement;
using dv::Vec2d;
using dv::World;
using dv::input::Held;
using dv::input::Phase;
using dv::input::Selected;
namespace ink = dv::ink;
namespace input = dv::input;

constexpr double kNear = 0.01;

struct Pad {
    Pad(const char* name, Forest& forest) : m(joining(name, dv::MachineKind::IPad, forest.main)), library(*m.world) {
        library.open();
        forest.machines.push_back(&m);
        machine = join(forest, m);
        REQUIRE(forest.until([&] { return bool(board = dv::machines::own_board(w())); }));
    }
    World& w() { return *m.world; }

    Machine m;
    dv::board::Library library;
    Id machine, board;
};

// An iPad's view, shown one to one, its finger and its Pencil, which has the lasso.
struct Hands {
    explicit Hands(Pad& pad) : w(pad.w()), holds(w), view(w.create(pad.machine)), finger(source(pad, input::Source::Finger)), pencil(source(pad, input::Source::Pencil)) {
        w.set(view, dv::ViewState{});
        const Id lasso = w.create(view);
        w.set(lasso, input::Lasso{});
        w.set(view, input::ActiveTool{lasso});
        router = std::make_unique<input::Router>(w, pad.library.picking(), view);
        input::install(*router, holds);
        dv::ink_input::install(*router, holds);
    }
    Id source(Pad& pad, input::Source category) {
        const Id part = w.create(pad.machine);
        w.add<dv::InputSource>(part);
        w.set(part, dv::InputCategory{category});
        w.set(part, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        return part;
    }
    void touch(Phase phase, Vec2d where, Id part) {
        if (phase == Phase::Down) ++pointer;
        router->on_screen(w.board_step(), 1);
        input::Input in;
        in.phase = phase;
        in.pointer = pointer;
        in.source = part;
        in.at = where;
        in.screen = {float(where.x), float(where.y)};
        router->feed(in);
    }
    void circle(Vec2d middle, double radius) {
        constexpr int kPoints = 60;
        for (int i = 0; i <= kPoints; ++i) {
            const double a = 2 * std::numbers::pi * i / kPoints;
            touch(i ? Phase::Move : Phase::Down, {middle.x + radius * std::cos(a), middle.y + radius * std::sin(a)}, pencil);
        }
        touch(Phase::Up, {middle.x + radius, middle.y}, pencil);
    }

    World& w;
    input::LocalHolds holds;
    Id view, finger, pencil;
    std::unique_ptr<input::Router> router;
    input::PointerId pointer = 0;
};

// A main node with two iPads, and three short lines the first one drew at the top left.
struct Table {
    Machine main = main_node("lasso-main");
    dv::board::Library library{*main.world};
    Id root = library.open();
    Forest forest{main, {}};
    Pad one{"lasso-one", forest}, two{"lasso-two", forest};
    Hands hands{one};
    std::vector<Id> lines;

    Table() {
        for (int i = 0; i < 3; ++i) {
            std::vector<ink::Sample> samples;
            for (int k = 0; k <= 10; ++k) {
                ink::Sample s;
                s.x = float(k) * 4;
                s.t = float(k) * 8;
                samples.push_back(s);
            }
            Placement at;
            at.pos = {100, 100.0 + 30 * i, 0};
            lines.push_back(ink::create(one.w(), samples, {}, {}, at, one.board));
        }
        REQUIRE(forest.until([&] { return std::all_of(lines.begin(), lines.end(), [&](Id e) { return there(e) && two.w().has<ink::Stroke>(there(e)); }); }));
    }
    World& w() { return *main.world; }
    // The same line in the second iPad's tree.
    Id there(Id e) {
        const Id copy = dv::share::in_tree(w(), e, two.machine);
        return copy && two.w().alive(copy) ? copy : Id{};
    }
    static Vec2d at(World& world, Id e) {
        const Placement& p = *world.get<Placement>(e);
        return {p.pos.x, p.pos.y};
    }
    size_t held(World& world, const std::vector<Id>& all) {
        return size_t(std::count_if(all.begin(), all.end(), [&](Id e) { return world.has<Held>(e) && world.get<Held>(e)->viewer == hands.view; }));
    }
    std::vector<Id> all_there() {
        std::vector<Id> out;
        for (Id e : lines) out.push_back(there(e));
        return out;
    }
    // The second iPad has nothing of the lasso, and the main node nothing but the marks in the first one's tree.
    void check_seen_by_one() {
        for (World* world : {&w(), &two.w()}) {
            CHECK(world->query<const input::LassoLoop>().count() == 0);
            CHECK(world->query<const input::SelectionDrag>().count() == 0);
        }
        CHECK(two.w().query<const Selected>().count() == 0);
        w().query<const Selected>().each([&](Id e, const Selected&) { CHECK(dv::machines::machine_of(w(), e) == one.machine); });
    }
};

TEST_CASE("lasso: the main node knows what an iPad has selected, and a second iPad sees it move and held but nothing of the lasso") {
    Table t;
    t.hands.circle({120, 130}, 80);
    REQUIRE(t.forest.until([&] { return t.w().query<const Selected>().count() == 3; }));
    for (Id line : t.lines) {
        REQUIRE(t.w().has<Selected>(line));
        CHECK(t.w().get<Selected>(line)->viewer == t.hands.view);
    }
    t.forest.run(30);
    t.check_seen_by_one();

    t.hands.touch(Phase::Down, {120, 115}, t.hands.finger);
    t.hands.touch(Phase::Move, {150, 115}, t.hands.finger);
    const std::vector<Id> there = t.all_there();
    CHECK(t.forest.until([&] { return t.held(t.w(), t.lines) == 3 && t.held(t.two.w(), there) == 3; }));
    t.hands.touch(Phase::Move, {170, 135}, t.hands.finger);
    CHECK(t.forest.until([&] {
        return std::all_of(t.lines.begin(), t.lines.end(), [&](Id e) {
            const Vec2d here = Table::at(t.one.w(), e), over_there = Table::at(t.two.w(), t.there(e));
            return here.x == 150 && over_there.x == here.x && over_there.y == here.y;
        });
    }));
    t.check_seen_by_one();
    t.hands.touch(Phase::Up, {170, 135}, t.hands.finger);
    CHECK(t.forest.until([&] { return t.held(t.w(), t.lines) == 0 && t.held(t.two.w(), there) == 0; }));

    // The second iPad selects the first line too, and the first one taps beside its own selection.
    const Id other_view = t.two.w().create(t.two.machine);
    t.two.w().set(there[0], Selected{other_view});
    REQUIRE(t.forest.until([&] { return t.w().has<Selected>(there[0]); }));
    CHECK(t.one.w().get<Selected>(t.lines[0])->viewer == t.hands.view);
    t.hands.touch(Phase::Down, {600, 600}, t.hands.finger);
    t.hands.touch(Phase::Up, {600, 600}, t.hands.finger);
    CHECK(t.forest.until([&] { return t.w().query<const Selected>().count() == 1; }));
    t.forest.run(30);
    REQUIRE(t.two.w().has<Selected>(there[0]));
    CHECK(t.two.w().get<Selected>(there[0])->viewer == other_view);
}

TEST_CASE("lasso: lines that main-node code moves stay under the finger that drags them together, and move on once it lifts") {
    Table t;
    t.w().system("drift", [](World& w) {
        w.query<Placement, const ink::Stroke>().without<Held>().each([](Id, Placement& p, const ink::Stroke&) { p.pos.x += 0.1; });
    });
    REQUIRE(t.forest.until([&] { return Table::at(t.one.w(), t.lines[0]).x > 101; }));
    t.hands.circle({130, 130}, 90);
    REQUIRE(t.forest.until([&] { return t.w().query<const Selected>().count() == 3; }));
    const std::vector<Id> there = t.all_there();
    std::vector<Vec2d> start;
    t.hands.touch(Phase::Down, {130, 115}, t.hands.finger);
    t.hands.touch(Phase::Move, {150, 115}, t.hands.finger);
    // From where the drag begins, in this iPad's next step.
    t.one.w().system_before("dv.selection", "test.start", [&](World& w) {
        if (start.empty())
            for (Id e : t.lines) start.push_back(Table::at(w, e));
    });
    const auto under = [&](World& world, const std::vector<Id>& all, double x, double y) {
        for (size_t i = 0; i < all.size(); ++i) {
            const Vec2d at = Table::at(world, all[i]);
            if (std::hypot(at.x - start[i].x - x, at.y - start[i].y - y) > kNear) return false;
        }
        return true;
    };
    REQUIRE(t.forest.until([&] { return t.held(t.w(), t.lines) == 3; }));
    REQUIRE(t.forest.until([&] { return t.one.m.sync->outbox() == 0; }));
    t.hands.touch(Phase::Move, {230, 155}, t.hands.finger);
    CHECK(t.forest.until([&] { return under(t.w(), t.lines, 100, 40) && under(t.two.w(), there, 100, 40); }));
    t.forest.run(30);
    CHECK(under(t.w(), t.lines, 100, 40));
    CHECK(under(t.one.w(), t.lines, 100, 40));
    t.hands.touch(Phase::Up, {230, 155}, t.hands.finger);
    CHECK(t.forest.until([&] { return Table::at(t.one.w(), t.lines[0]).x > start[0].x + 101; }));
}

TEST_CASE("lasso: a finger that rests on selected lines while its iPad's link goes down has them again by itself once it is back") {
    Table t;
    t.hands.circle({120, 130}, 80);
    REQUIRE(t.forest.until([&] { return t.w().query<const Selected>().count() == 3; }));
    t.hands.touch(Phase::Down, {120, 115}, t.hands.finger);
    t.hands.touch(Phase::Move, {150, 115}, t.hands.finger);
    REQUIRE(t.forest.until([&] { return t.held(t.w(), t.lines) == 3; }));
    t.one.m.stack->pause();
    const std::vector<Id> there = t.all_there();
    REQUIRE(t.forest.until([&] { return t.held(t.w(), t.lines) == 0 && t.held(t.two.w(), there) == 0; }));
    const Id other = t.two.w().create(t.two.machine);
    const auto holder = [](World& w, Id line) { return w.has<Held>(line) ? w.get<Held>(line)->viewer : Id{}; };
    bool taken = false;
    SUBCASE("nobody else took one") {}
    SUBCASE("a finger on the second iPad took the first line meanwhile: one of the two has it, for everybody") {
        taken = true;
        t.two.w().set(there[0], Held{other});
        REQUIRE(t.forest.until([&] { return holder(t.w(), t.lines[0]) == other; }));
    }
    t.one.m.stack->unpause();
    REQUIRE(t.forest.until([&] { return up(t.w(), dv::kMainMachine, t.one.machine) && up(t.one.w(), t.one.machine, dv::kMainMachine); }));
    t.forest.run(30);
    // The second one's, unless the first iPad marked it again before it had heard: of two at once the last has it.
    const Id has_first = holder(t.w(), t.lines[0]);
    CHECK((has_first == t.hands.view || (taken && has_first == other)));
    for (size_t i = 0; i < t.lines.size(); ++i) {
        CAPTURE(i);
        const Id has_it = i ? t.hands.view : has_first;
        CHECK(holder(t.w(), t.lines[i]) == has_it);
        CHECK(holder(t.one.w(), t.lines[i]) == has_it);
        CHECK(holder(t.two.w(), there[i]) == has_it);
    }
    t.hands.touch(Phase::Up, {150, 115}, t.hands.finger);
    CHECK(t.forest.until([&] { return t.held(t.w(), t.lines) == 0; }));
}

TEST_CASE("lasso: what an iPad has selected outlives a short drop of its link, but not its app: closed and opened again, nothing is selected on either side") {
    Machine main = main_node("lasso-main");
    dv::board::Library library(*main.world);
    library.open();
    Forest forest{main, {}};
    const auto selected = [](World& w) { return w.query<const Selected>().count(); };
    Id machine, line, card;
    const auto away = [&] { return forest.until([&] { return !up(*main.world, dv::kMainMachine, machine); }); };
    {
        Pad pad{"lasso-one", forest};
        Hands hands{pad};
        World& w = pad.w();
        machine = pad.machine;
        line = ink::create(w, std::vector<ink::Sample>{{0, 0, -1, 0}, {20, 0, -1, 8}, {40, 0, -1, 16}}, {}, {}, Placement{{100, 100, 0}}, pad.board);
        card = w.create(pad.board, Placement{{100, 130, 0}}, dv::Bounds{{0, 0, 0}, {40, 40, 0}}, input::Draggable{});
        REQUIRE(forest.until([&] { return main.world->has<ink::Stroke>(line) && main.world->has<input::Draggable>(card); }));
        hands.circle({120, 130}, 80);
        REQUIRE(forest.until([&] { return selected(*main.world) == 2; }));

        pad.m.stack->pause();
        REQUIRE(away());
        pad.m.stack->unpause();
        REQUIRE(forest.until([&] { return up(*main.world, dv::kMainMachine, machine) && up(w, machine, dv::kMainMachine); }));
        forest.run(30);
        CHECK(selected(*main.world) == 2);
        CHECK(selected(w) == 2);
        forest.machines.clear();
    }
    REQUIRE(away());
    // The app opens again; before any touch code runs there, what it gets from the main node has no old mark.
    Pad pad{"lasso-one", forest};
    REQUIRE(pad.machine == machine);
    REQUIRE(forest.until([&] { return pad.w().has<ink::Stroke>(line) && pad.w().has<input::Draggable>(card); }));
    CHECK(selected(pad.w()) == 0);
    CHECK(selected(*main.world) == 0);
}

TEST_CASE("lasso: an iPad's lasso picks nothing while the main node has dv.lasso switched off in that iPad's tree, and works again once it is on") {
    Table t;
    const dv::Machine ipad{t.one.machine};
    t.w().enable_system(ipad, "dv.lasso", false);
    REQUIRE(t.forest.until([&] { return !t.one.w().has_system("dv.lasso"); }));
    CHECK(t.one.w().has_system("dv.selection"));
    t.hands.circle({120, 130}, 80);
    CHECK(t.one.w().query<const input::LassoLoop>().count() == 0);
    t.w().enable_system(ipad, "dv.lasso", true);
    REQUIRE(t.forest.until([&] { return t.one.w().has_system("dv.lasso"); }));
    t.forest.run(20);
    CHECK(t.one.w().query<const Selected>().count() == 0);
    t.hands.circle({120, 130}, 80);
    CHECK(t.forest.until([&] { return t.w().query<const Selected>().count() == 3; }));
}

} // namespace
} // namespace quic_test
