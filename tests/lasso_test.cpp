// The lasso on one iPad: what a loop picks, how the selection moves together, and what ends it.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <numbers>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/save.hpp"
#include "input_rig.hpp"
#include "scratch_dir.hpp"

using namespace input_rig;

namespace {

constexpr double kNear = 1e-3;
constexpr double kFrameMs = 1000.0 / 120;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif

using Ids = std::set<uint64_t>;

Ids ids(const std::vector<Id>& all) {
    Ids out;
    for (Id id : all) out.insert(id.v);
    return out;
}

// Points along a box's sides, back to just before the first.
std::vector<Vec2d> around(Vec2d min, Vec2d max) {
    constexpr int kEachSide = 12;
    const Vec2d corners[] = {min, {max.x, min.y}, max, {min.x, max.y}, min};
    std::vector<Vec2d> out;
    for (int side = 0; side < 4; ++side)
        for (int i = 0; i < kEachSide; ++i) {
            const double t = double(i) / kEachSide;
            const Vec2d a = corners[side], b = corners[side + 1];
            out.push_back({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t});
        }
    return out;
}

// An iPad whose Pencil has the lasso.
struct Board : Rig {
    LocalHolds holds{*w};
    Id tool;
    PointerId contacts = 0;
    std::vector<std::pair<Id, Stage>> stages;
    // What was given a new place in the last step.
    Ids placed;

    Board() {
        install(*router, holds);
        ink_input::install(*router, holds);
        w->on<Interaction>([this](World&, Id id, const Interaction& e) { stages.push_back({id, e.stage}); });
        w->system(World::Phase::Publish, "test.placed", [this](World& world) {
            placed.clear();
            for (const Change& c : world.step_changes())
                if (c.type == world.type<Placement>()) placed.insert(c.id.v);
        });
        tool = w->create(viewer);
        w->set(tool, Lasso{});
        w->set(viewer, ActiveTool{tool});
        settle();
    }
    // A straight line of ink.
    Id stroke(Vec2d from, Vec2d to, Id parent = {}) {
        constexpr int kSamples = 20;
        std::vector<ink::Sample> samples;
        for (int i = 0; i <= kSamples; ++i) {
            ink::Sample s;
            s.x = float((to.x - from.x) * i / kSamples);
            s.y = float((to.y - from.y) * i / kSamples);
            s.t = float(i) * 8;
            samples.push_back(s);
        }
        ink::Brush brush;
        brush.thinning = 0;
        Placement at;
        at.pos = {from.x, from.y, 0};
        return ink::create(*w, samples, brush, {}, at, parent ? parent : root);
    }
    // A square a hand may move.
    Id card(double x, double y, float size = 40, Id parent = {}) {
        const Id e = box(x, y, size, size, parent);
        w->set(e, Draggable{});
        return e;
    }
    PointerId down(Vec2d at, Source source = Source::Finger) {
        feed(pointer(++contacts, Phase::Down, at.x, at.y, source));
        return contacts;
    }
    void move(PointerId contact, Vec2d at, Source source = Source::Finger) { feed(pointer(contact, Phase::Move, at.x, at.y, source)); }
    void up(PointerId contact, Vec2d at, Source source = Source::Finger) {
        feed(pointer(contact, Phase::Up, at.x, at.y, source));
        settle();
    }
    // A touch that goes from one point to another, with a step on the way.
    void drag(Vec2d from, Vec2d to, Source source = Source::Finger) {
        const PointerId contact = down(from, source);
        move(contact, {(from.x + to.x) / 2, (from.y + to.y) / 2}, source);
        settle();
        move(contact, to, source);
        up(contact, to, source);
    }
    void tap(Vec2d at) { up(down(at), at); }
    // The Pencil draws this loop and lifts.
    void circle(const std::vector<Vec2d>& loop) {
        const PointerId contact = down(loop.front(), Source::Pencil);
        for (Vec2d p : loop) move(contact, p, Source::Pencil);
        up(contact, loop.back(), Source::Pencil);
    }
    Ids selected() {
        Ids out;
        w->query<const Selected>().each([&](Id id, const Selected& s) {
            if (s.viewer == viewer) out.insert(id.v);
        });
        return out;
    }
    Vec2d local(Id e) {
        const Placement& p = *w->get<Placement>(e);
        return {p.pos.x, p.pos.y};
    }
    Vec2d on_board(Id e) {
        const WorldPlacement& p = *w->get<WorldPlacement>(e);
        return {p.pos.x, p.pos.y};
    }
    size_t strokes() { return w->query<const ink::Stroke>().count(); }
};

bool near(Vec2d a, Vec2d b) { return std::hypot(a.x - b.x, a.y - b.y) < kNear; }

} // namespace

TEST_CASE("lasso: a loop picks the three strokes and the card in it, neither what is outside nor what no hand may move, and its line is there only while the Pencil draws") {
    Board b;
    const Id one = b.stroke({100, 100}, {140, 100}), two = b.stroke({100, 130}, {140, 130}), three = b.stroke({100, 160}, {140, 160});
    const Id card = b.card(160, 90);
    b.stroke({400, 100}, {440, 100});
    b.card(400, 200);
    b.box(160, 140, 20, 20);
    b.settle();
    const std::vector<Vec2d> loop = around({80, 80}, {220, 180});
    const PointerId pencil = b.down(loop.front(), Source::Pencil);
    for (size_t i = 1; i < loop.size() / 2; ++i) b.move(pencil, loop[i], Source::Pencil);
    b.settle();
    REQUIRE(b.w->has<LassoLoop>(b.viewer));
    CHECK(b.w->get<LassoLoop>(b.viewer)->count > loop.size() / 4);
    CHECK(b.w->get<LassoLoop>(b.viewer)->closed == 0);
    CHECK(b.selected().empty());
    for (size_t i = loop.size() / 2; i < loop.size(); ++i) b.move(pencil, loop[i], Source::Pencil);
    b.up(pencil, loop.back(), Source::Pencil);
    CHECK(b.selected() == ids({one, two, three, card}));
    CHECK_FALSE(b.w->has<LassoLoop>(b.viewer));
    CHECK(b.strokes() == 4);
}

TEST_CASE("lasso: a thing counts when most of it is inside, ink by its line and a group without a size by what is in it") {
    Board b;
    // The loop's right side is at 200.
    const Id most_ink = b.stroke({140, 100}, {240, 100});
    b.stroke({160, 120}, {260, 120});
    const Id most_card = b.card(175, 140);
    b.card(185, 190);
    const Id group = b.w->create(b.root);
    b.w->set(group, Placement{});
    b.w->set(group, Draggable{});
    for (double x : {100, 130, 300}) b.box(x, 240, 20, 20, group);
    b.settle();
    b.circle(around({80, 80}, {200, 280}));
    CHECK(b.selected() == ids({most_ink, most_card, group}));
}

TEST_CASE("lasso: a loop that crosses itself takes in everything it goes around, however long its line is") {
    Board b;
    const Id left = b.stroke({140, 190}, {140, 210}), right = b.stroke({260, 190}, {260, 210});
    b.stroke({200, 100}, {200, 120});
    b.settle();
    // An eight around both, drawn over itself many times.
    constexpr int kTurns = 40, kPoints = 100;
    std::vector<Vec2d> eight;
    for (int i = 0; i <= kTurns * kPoints; ++i) {
        const double a = 2 * std::numbers::pi * i / kPoints;
        eight.push_back({200 + 120 * std::sin(a), 200 + 60 * std::sin(2 * a)});
    }
    b.circle(eight);
    CHECK(b.selected() == ids({left, right}));
}

TEST_CASE("lasso: what stands on a picked thing isn't picked too and goes along with it once; picked alone it moves where it stands") {
    Board b;
    const Id panel = b.card(100, 100, 100);
    const Id button = b.card(10, 10, 20, panel);
    const Id note = b.stroke({40, 60}, {80, 60}, panel);
    b.settle();
    b.circle(around({70, 70}, {230, 230}));
    REQUIRE(b.selected() == ids({panel}));
    b.drag({180, 180}, {280, 210});
    CHECK(near(b.on_board(panel), {200, 130}));
    CHECK(near(b.on_board(button), {210, 140}));
    CHECK(near(b.on_board(note), {240, 190}));
    CHECK(near(b.local(button), {10, 10}));
    b.tap({500, 400});
    b.circle(around({205, 135}, {235, 165}));
    REQUIRE(b.selected() == ids({button}));
    b.drag({220, 150}, {250, 150});
    CHECK(near(b.on_board(button), {240, 140}));
    CHECK(near(b.on_board(panel), {200, 130}));
}

TEST_CASE("lasso: dragging inside the frame, with a finger or the Pencil, moves all of it together in the same steps, held until the lift") {
    for (const Source hand : {Source::Finger, Source::Pencil})
        for (const Vec2d from : {Vec2d{180, 110}, Vec2d{150, 145}}) {
            CAPTURE(from.x);
            CAPTURE(int(hand));
            Board b;
            const Id line = b.stroke({100, 100}, {140, 100}), other = b.stroke({100, 180}, {140, 180});
            // The first touch goes down on this card, the second between the things.
            const Id card = b.card(160, 90);
            // Smaller and on its side, so it has to move by another way inside its parent.
            const Id tilted = b.w->create(b.root);
            Placement turned;
            turned.pos = {160, 160, 0};
            turned.rot = turn(float(std::numbers::pi / 2));
            turned.scale = {0.5f, 0.5f, 0.5f};
            b.w->set(tilted, turned);
            const Id inside = b.card(0, 0, 40, tilted);
            const Id apart = b.card(400, 100);
            b.settle();
            const std::vector<Id> things = {line, other, card, inside};
            b.circle(around({80, 80}, {220, 220}));
            REQUIRE(b.selected() == ids(things));
            std::vector<Vec2d> start;
            for (Id e : things) start.push_back(b.on_board(e));
            const auto all_moved = [&](Vec2d by) {
                for (size_t i = 0; i < things.size(); ++i)
                    if (!near(b.on_board(things[i]), {start[i].x + by.x, start[i].y + by.y})) return false;
                return true;
            };
            const auto held = [&] {
                return std::count_if(things.begin(), things.end(), [&](Id e) {
                    const Held* mark = b.w->get<Held>(e);
                    return mark && mark->viewer == b.viewer;
                });
            };
            const PointerId contact = b.down(from, hand);
            b.move(contact, {from.x + 5, from.y}, hand);
            b.settle();
            CHECK(held() == 0);
            CHECK(b.placed.empty());
            b.move(contact, {from.x + 30, from.y}, hand);
            b.settle();
            CHECK(held() == 4);
            CHECK(all_moved({30, 0}));
            CHECK(b.placed == ids(things));
            b.move(contact, {from.x + 40, from.y + 10}, hand);
            b.move(contact, {from.x + 60, from.y + 40}, hand);
            b.settle();
            CHECK(all_moved({60, 40}));
            CHECK(b.placed == ids(things));
            b.settle();
            CHECK(b.placed.empty());
            b.up(contact, {from.x + 60, from.y + 40}, hand);
            CHECK(held() == 0);
            CHECK(all_moved({60, 40}));
            CHECK(b.selected() == ids(things));
            CHECK(near(b.on_board(apart), {400, 100}));
            CHECK(b.stages.size() == things.size() * 4);
            CHECK(b.strokes() == 2);
        }
}

TEST_CASE("lasso: a thing keeps its limits when all move, one another iPad's finger has stays with it, and one whose code moves it is told of the drag") {
    Board b;
    const Id free = b.card(100, 100), rail = b.card(150, 100), grid = b.card(100, 150), theirs = b.card(150, 150), coded = b.card(200, 100);
    b.w->write<Draggable>(rail)->axes = kAxisX;
    b.w->write<Draggable>(grid)->snap = {50, 50};
    b.w->write<Draggable>(coded)->runs = RunsOn::Node;
    b.w->set(theirs, Held{b.other_machine()});
    b.settle();
    b.circle(around({80, 80}, {260, 210}));
    REQUIRE(b.selected().size() == 5);
    b.drag({145, 145}, {175, 185});
    CHECK(near(b.local(free), {130, 140}));
    CHECK(near(b.local(rail), {180, 100}));
    CHECK(near(b.local(grid), {150, 200}));
    CHECK(near(b.local(theirs), {150, 150}));
    CHECK(b.w->get<Held>(theirs)->viewer == b.other_machine());
    CHECK(near(b.local(coded), {200, 100}));
    REQUIRE(b.raised<Drag>().size() >= 3);
    CHECK(b.raised<Drag>().front().first == coded);
    CHECK(b.raised<Drag>().front().second.stage == Stage::Began);
    CHECK(b.raised<Drag>().back().second.stage == Stage::Ended);
    CHECK(near(b.raised<Drag>().back().second.translation, {30, 40}));
}

TEST_CASE("lasso: what is deleted or taken by another iPad's finger leaves the drag, and a cancelled touch lets the rest go where it is") {
    Board b;
    const Id gone = b.card(100, 100), taken = b.card(160, 100), kept = b.card(220, 100);
    b.settle();
    b.circle(around({80, 80}, {280, 160}));
    REQUIRE(b.selected() == ids({gone, taken, kept}));
    const PointerId finger = b.down({120, 120});
    b.move(finger, {150, 120});
    b.settle();
    REQUIRE(near(b.local(kept), {250, 100}));
    REQUIRE(b.w->has<Held>(taken));
    b.w->destroy(gone);
    b.w->set(taken, Held{b.other_machine()});
    b.move(finger, {150, 160});
    b.settle();
    CHECK(near(b.local(kept), {250, 140}));
    CHECK(near(b.local(taken), {190, 100}));
    b.feed(pointer(finger, Phase::Cancel, 150, 160));
    b.settle();
    CHECK(near(b.local(kept), {250, 140}));
    CHECK_FALSE(b.w->has<Held>(kept));
    REQUIRE(b.w->has<Held>(taken));
    CHECK(b.w->get<Held>(taken)->viewer == b.other_machine());
    CHECK_FALSE(b.w->has<SelectionDrag>(b.viewer));
}

TEST_CASE("lasso: a tap beside the frame, the next loop and another tool end the selection; moving the board, two fingers, a tap inside and the lasso again don't") {
    struct Case {
        const char* what;
        std::function<void(Board&)> act;
        bool ends;
    };
    const Case cases[] = {
        {"a tap beside it", [](Board& b) { b.tap({500, 400}); }, true},
        {"the Pencil's tap beside it", [](Board& b) { b.circle({{500, 400}}); }, true},
        {"a loop around nothing", [](Board& b) { b.circle(around({400, 300}, {500, 400})); }, true},
        {"the next loop's first point", [](Board& b) { b.down({400, 300}, Source::Pencil), b.settle(); }, true},
        {"the pen",
         [](Board& b) {
             const Id pen = b.w->create(b.viewer);
             b.w->set(pen, ink_input::InkTool{});
             b.w->set(b.viewer, ActiveTool{pen});
             b.settle();
         },
         true},
        {"moving the board", [](Board& b) { b.drag({500, 400}, {400, 400}); }, false},
        {"two fingers",
         [](Board& b) {
             const PointerId one = b.down({500, 400}), two = b.down({600, 400});
             b.up(one, {500, 400});
             b.up(two, {600, 400});
         },
         false},
        {"a hand that rests beside it while the Pencil moves it",
         [](Board& b) {
             const PointerId hand = b.down({500, 400});
             b.drag({120, 100}, {160, 100}, Source::Pencil);
             b.up(hand, {500, 400});
         },
         false},
        {"a hand that taps beside it while the Pencil is down",
         [](Board& b) {
             const PointerId pencil = b.down({120, 100}, Source::Pencil);
             b.tap({500, 400});
             b.up(pencil, {120, 100}, Source::Pencil);
         },
         false},
        {"a tap inside", [](Board& b) { b.tap({120, 100}); }, false},
        {"the lasso again", [](Board& b) { b.w->set(b.viewer, ActiveTool{b.tool}), b.settle(); }, false},
    };
    for (const Case& c : cases) {
        CAPTURE(c.what);
        Board b;
        const Id line = b.stroke({100, 100}, {140, 100});
        b.settle();
        b.circle(around({80, 80}, {160, 120}));
        REQUIRE(b.selected() == ids({line}));
        c.act(b);
        CHECK(b.selected().empty() == c.ends);
    }
}

TEST_CASE("lasso: a finger on a thing outside the frame drags it alone, and one on a selected app, which takes its touches itself, drags the selection") {
    Board b;
    const Id app = b.card(100, 100), line = b.stroke({100, 160}, {140, 160}), apart = b.card(400, 100);
    b.raw_input(app);
    b.settle();
    b.circle(around({80, 80}, {160, 180}));
    REQUIRE(b.selected() == ids({app, line}));
    b.drag({420, 120}, {460, 120});
    CHECK(near(b.local(apart), {440, 100}));
    CHECK(near(b.local(line), {100, 160}));
    b.drag({120, 120}, {160, 120});
    CHECK(near(b.local(app), {140, 100}));
    CHECK(near(b.local(line), {140, 160}));
    CHECK(near(b.local(apart), {440, 100}));
}

TEST_CASE("lasso: what code selects itself has a frame that a finger drags with any tool, while the pen goes on drawing") {
    Board b;
    const Id pen = b.w->create(b.viewer);
    b.w->set(pen, ink_input::InkTool{});
    b.w->set(b.viewer, ActiveTool{pen});
    const Id card = b.card(100, 100);
    b.settle();
    b.w->set(card, Selected{b.viewer});
    b.settle();
    const auto place = [&](Id id) { return b.w->get<WorldPlacement>(id); };
    const Box2 frame = selection_frame(*b.w, b.viewer, 2, place);
    CHECK(near(frame.min, {94, 94}));
    CHECK(near(frame.max, {146, 146}));
    CHECK(selection_frame(*b.w, b.other_machine(), 2, place).empty());
    b.drag({95, 95}, {145, 95});
    CHECK(near(b.local(card), {150, 100}));
    b.drag({160, 110}, {190, 110}, Source::Pencil);
    CHECK(near(b.local(card), {150, 100}));
    CHECK(b.strokes() == 1);
}

TEST_CASE("lasso: its tool says how far the frame stands off, also while the pen is in use, a finger takes it there, and without dv.selection there is none") {
    Board b;
    const Id pen = b.w->create(b.viewer), card = b.card(100, 100);
    b.w->set(pen, ink_input::InkTool{});
    b.w->set(b.viewer, ActiveTool{pen});
    b.settle();
    b.w->set(card, Selected{b.viewer});
    b.settle();
    const auto frame = [&] { return selection_frame(*b.w, b.viewer, 2, [&](Id id) { return b.w->get<WorldPlacement>(id); }); };
    Lasso wide;
    wide.margin = 60;
    b.w->set(b.tool, wide);
    CHECK(near(frame().min, {70, 70}));
    CHECK(near(frame().max, {170, 170}));
    b.drag({50, 120}, {90, 120});
    CHECK(near(b.local(card), {140, 100}));
    b.w->stop_system("dv.selection");
    CHECK(frame().empty());
}

TEST_CASE("lasso: of what code selected, a drag moves only ink and what is Draggable, also when that stands on something that stays") {
    Board b;
    const Id pinned = b.box(100, 100, 60, 60), note = b.card(10, 10, 20, pinned), line = b.stroke({100, 200}, {140, 200}), card = b.card(200, 100);
    for (Id id : {pinned, note, line, card}) b.w->set(id, Selected{b.viewer});
    b.settle();
    b.stages.clear();
    b.drag({220, 120}, {260, 120});
    CHECK(near(b.local(pinned), {100, 100}));
    CHECK(near(b.local(note), {50, 10}));
    CHECK(near(b.local(line), {140, 200}));
    CHECK(near(b.local(card), {240, 100}));
    CHECK(std::none_of(b.stages.begin(), b.stages.end(), [&](const auto& s) { return s.first == pinned; }));
    CHECK(b.selected() == ids({pinned, note, line, card}));
}

TEST_CASE("lasso: a selection in which nothing may be moved keeps its frame, and a drag inside it pans the board, moves a card there or draws the next loop") {
    Board b;
    const Id pinned = b.box(100, 100, 200, 200), card = b.card(200, 200);
    b.w->set(pinned, Selected{b.viewer});
    b.settle();
    const auto camera = [&] { return b.w->get<ViewState>(b.viewer)->camera.x; };
    const double before = camera();
    b.drag({120, 120}, {160, 120});
    CHECK(camera() == doctest::Approx(before - 40));
    CHECK(near(b.local(pinned), {100, 100}));
    b.drag({220, 220}, {260, 220});
    CHECK(near(b.local(card), {240, 200}));
    CHECK(b.selected() == ids({pinned}));
    CHECK(!selection_frame(*b.w, b.viewer, 1, [&](Id id) { return b.w->get<WorldPlacement>(id); }).empty());
    b.circle(around({230, 190}, {290, 250}));
    CHECK(b.selected() == ids({card}));
}

TEST_CASE("lasso: code replaces what a loop picks and how the selection moves by the systems' names") {
    Board b;
    const Id line = b.stroke({100, 100}, {140, 100}), card = b.card(100, 120);
    b.settle();
    REQUIRE(b.w->has_system("dv.lasso"));
    REQUIRE(b.w->has_system("dv.selection"));
    // Whatever is circled, only the card is picked, and it moves twice as far.
    b.w->replace_system("dv.lasso", [&](World& w) {
        const LassoLoop* loop = w.get<LassoLoop>(b.viewer);
        if (!loop || !loop->closed) return;
        w.remove<LassoLoop>(b.viewer);
        w.set(card, Selected{b.viewer});
    });
    b.w->replace_system("dv.selection", [&](World& w) {
        const SelectionDrag* drag = w.get<SelectionDrag>(b.viewer);
        if (!drag) return;
        w.write<Placement>(card)->pos.x = 100 + 2 * (drag->to.x - drag->from.x);
        if (drag->stage != Stage::Began) w.remove<SelectionDrag>(b.viewer);
    });
    b.circle(around({80, 80}, {160, 180}));
    CHECK(b.selected() == ids({card}));
    b.drag({120, 140}, {160, 140});
    CHECK(near(b.local(card), {180, 120}));
    CHECK(near(b.local(line), {100, 100}));
}

TEST_CASE("lasso: touches do without dv.lasso and dv.selection while they are switched off, also from the middle of a loop or a drag, and nothing of it is left once they are back") {
    Board b;
    const Id first = b.card(100, 100), second = b.card(160, 100);
    b.settle();
    const std::vector<Vec2d> both = around({80, 80}, {220, 160});
    const auto line = [&] { return b.w->has<LassoLoop>(b.viewer); };
    const auto begin_loop = [&] {
        const PointerId pencil = b.down(both.front(), Source::Pencil);
        for (size_t i = 1; i < 40; ++i) b.move(pencil, both[i], Source::Pencil);
        b.settle();
        REQUIRE(line());
        return pencil;
    };

    const PointerId halfway = begin_loop();
    b.w->stop_system("dv.lasso");
    b.move(halfway, both[40], Source::Pencil);
    CHECK_FALSE(line());
    b.up(halfway, both[41], Source::Pencil);
    b.circle(both);
    b.w->set(first, Selected{b.viewer});
    b.tap({500, 400});
    CHECK_FALSE(line());
    CHECK(b.selected() == ids({first}));
    b.w->remove<Selected>(first);
    b.w->system("dv.lasso");
    b.settle();
    CHECK(b.selected().empty());

    // It lifts in the very step that switches it off.
    const PointerId last = begin_loop();
    b.feed(pointer(last, Phase::Up, both[40].x, both[40].y, Source::Pencil));
    b.w->stop_system("dv.lasso");
    b.settle();
    b.tap({500, 400});
    CHECK_FALSE(line());
    b.w->system("dv.lasso");
    b.circle(both);
    REQUIRE(b.selected() == ids({first, second}));

    const PointerId finger = b.down({120, 120});
    b.move(finger, {150, 120});
    b.settle();
    REQUIRE(b.w->has<Held>(first));
    REQUIRE(near(b.local(first), {130, 100}));
    b.w->stop_system("dv.selection");
    b.move(finger, {180, 120});
    b.settle();
    CHECK_FALSE(b.w->has<SelectionDrag>(b.viewer));
    for (Id card : {first, second}) CHECK_FALSE(b.w->has<Held>(card));
    b.up(finger, {180, 120});
    CHECK(near(b.local(first), {130, 100}));
    b.drag({150, 120}, {190, 120});
    CHECK(near(b.local(first), {170, 100}));
    CHECK(near(b.local(second), {190, 100}));
    b.w->system("dv.selection");
    b.settle();
    CHECK(near(b.local(first), {170, 100}));
    CHECK(near(b.local(second), {190, 100}));
    b.drag({200, 120}, {200, 160});
    CHECK(near(b.local(first), {170, 140}));
    CHECK(near(b.local(second), {190, 140}));
}

TEST_CASE("lasso: Selected syncs, and is neither copied with its entity nor saved; the line and the drag never leave the iPad") {
    ScratchDir dir;
    Board b;
    const auto flags = [&](TypeId t) { return b.w->store().type(t).flags; };
    CHECK((flags(b.w->type<Selected>()) & kTypeNoSync) == 0);
    CHECK((flags(b.w->type<LassoLoop>()) & kTypeNoSync) != 0);
    CHECK((flags(b.w->type<SelectionDrag>()) & kTypeNoSync) != 0);
    Id e;
    {
        save::Saver saver(*b.w, dir.path, 1);
        e = b.card(0, 0);
        b.w->set(e, Selected{b.viewer});
        CHECK_FALSE(b.w->has<Selected>(b.w->copy(e)));
        b.settle();
        saver.flush();
    }
    const save::Loaded saved = save::load(dir.path, size_t(1) << 30);
    REQUIRE(saved.world);
    CHECK(saved.world->has<Placement>(e));
    CHECK_FALSE(saved.world->has<Selected>(e));
}

TEST_CASE("lasso: closing a loop on a board of 10,000 strokes takes less than a frame at 120 a second") {
    using Clock = std::chrono::steady_clock;
    constexpr int kSide = 100, kPoints = 1000, kRounds = 5;
    constexpr double kCell = 40;
    Board b;
    for (int i = 0; i < kSide * kSide; ++i) {
        const Vec2d at{(i % kSide) * kCell, (i / kSide) * kCell};
        b.stroke(at, {at.x + 30, at.y + 12});
    }
    b.settle();
    const auto step_ms = [&] {
        const Clock::time_point start = Clock::now();
        b.settle();
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    const double middle = kSide * kCell / 2;
    double closing = INFINITY, drawing = INFINITY;
    for (int round = 0; round < kRounds; ++round) {
        b.tap({-500, -500});
        const PointerId pencil = b.down({2 * middle, middle}, Source::Pencil);
        for (int i = 1; i < kPoints; ++i) {
            const double a = 2 * std::numbers::pi * i / kPoints;
            b.move(pencil, {middle + middle * std::cos(a), middle + middle * std::sin(a)}, Source::Pencil);
        }
        b.settle();
        drawing = std::min(drawing, step_ms());
        b.feed(pointer(pencil, Phase::Up, 2 * middle, middle, Source::Pencil));
        closing = std::min(closing, step_ms());
    }
    const size_t picked = b.selected().size();
    const PointerId finger = b.down({middle, middle});
    b.move(finger, {middle + 40, middle});
    b.settle();
    b.move(finger, {middle + 80, middle});
    const double moving = step_ms();
    CHECK(b.placed.size() == picked);
    MESSAGE("a loop around " << picked << " of 10,000 strokes: the step that closes it takes " << closing << " ms, one while it is drawn " << drawing
                             << " ms, one that moves them all " << moving << " ms");
    CHECK(picked > 7000);
    CHECK(picked < 8500);
    if (!kSanitized) CHECK(closing < kFrameMs);
}
