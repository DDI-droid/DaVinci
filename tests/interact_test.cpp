#include <doctest/doctest.h>

#include <map>

#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/save.hpp"
#include "input_rig.hpp"
#include "scratch_dir.hpp"

using namespace input_rig;
using ink_input::Cut;
using ink_input::PartialEraser;

namespace {

// A hold port the test drives: grants, leaves pending or refuses, and restores the owner's values on a refusal.
struct FakeHolds : Holds {
    struct Held {
        Id element, target;
        std::vector<TypeId> writes;
        HoldState state;
        Placement original;
    };
    World& w;
    HoldState next = HoldState::Granted;
    std::map<uint64_t, Held> holds;
    std::vector<uint64_t> ended, cancelled;
    size_t writes = 0;
    explicit FakeHolds(World& w) : w(w) {}
    uint64_t claim(Id element, Id target, std::span<const TypeId> types) override {
        uint64_t n = holds.size() + 1;
        const Placement* p = w.get<Placement>(target);
        holds[n] = {element, target, {types.begin(), types.end()}, next, p ? *p : Placement{}};
        return n;
    }
    HoldState state(uint64_t h) override { return holds.count(h) ? holds[h].state : HoldState::Ended; }
    bool write(uint64_t h, TypeId t, const void* v) override {
        Held& x = holds[h];
        if (x.state == HoldState::Refused || x.state == HoldState::Ended) return false;
        if (std::find(x.writes.begin(), x.writes.end(), t) == x.writes.end()) return false;
        ++writes;
        w.set_raw(x.target, t, v);
        return true;
    }
    void end(uint64_t h) override {
        ended.push_back(h);
        holds[h].state = HoldState::Ended;
    }
    void cancel(uint64_t h) override {
        cancelled.push_back(h);
        holds[h].state = HoldState::Ended;
    }
    void refuse(uint64_t h) {
        holds[h].state = HoldState::Refused;
        w.set(holds[h].target, holds[h].original);
    }
};

struct Board : Rig {
    FakeHolds holds{*w};
    std::vector<std::pair<Id, Interaction>> phases;
    std::vector<std::pair<Id, Cut>> cuts;
    Board() {
        install(*router, holds);
        ink_input::install(*router, holds);
        w->on<Interaction>([this](World&, Id id, const Interaction& e) { phases.push_back({id, e}); });
        w->on<Cut>([this](World&, Id id, const Cut& c) { cuts.push_back({id, c}); });
        settle();
    }
    std::vector<Stage> stages(Id e) const {
        std::vector<Stage> out;
        for (auto& [id, p] : phases)
            if (id == e) out.push_back(p.stage);
        return out;
    }
    Vec3d pos(Id e) { return w->get<Placement>(e)->pos; }
    void drag(PointerId id, Vec2d from, Vec2d to, Source s = Source::Finger) {
        feed(pointer(id, Phase::Down, from.x, from.y, s));
        feed(pointer(id, Phase::Move, to.x, to.y, s));
        feed(pointer(id, Phase::Up, to.x, to.y, s));
    }
    Id in_other_tree(double x, double y) {
        Id e = box(x, y, 10, 10, other_machine());
        w->set(e, Erasable{});
        return e;
    }
    Id tool(bool whole) {
        Id t = w->create();
        if (whole) w->set(t, ObjectEraser{});
        else w->set(t, PartialEraser{});
        w->set(viewer, ActiveTool{t});
        return t;
    }
    void let_fingers_draw() {
        RouterSettings s = router->settings();
        s.pencil_only_draws = false;
        router->set_settings(s);
    }
};

// The rig as an iPad's world: no root, its first element the machine's own, and the board element pairing makes under it.
struct OnIPad : Board {
    Id board;
    OnIPad() {
        DV_CHECK(root == Id(kIPad, 1), "the rig's first element is not the machine's");
        w->remove<Root>(root);
        w->remove<Inkable>(root);
        w->remove<Placement>(root);
        board = w->create(root);
        w->add<machines::Board>(board);
        w->add<Inkable>(board);
        w->set(board, Placement{});
        settle();
        w->follow_registry(true);
    }
};

template <class E> std::vector<Stage> stages_of(const Raised<E>& raised) {
    std::vector<Stage> out;
    for (const auto& [id, e] : raised) out.push_back(e.stage);
    return out;
}

size_t count_strokes(World& w) { return w.query<const ink::Stroke>().count(); }

} // namespace

TEST_CASE("ink: the board is Inkable and artifacts own local annotation children") {
    Board b;
    CHECK(b.w->has<Inkable>(b.root));
    Id artifact = b.box(200, 100, 100, 100);
    b.w->add<Inkable>(artifact);
    b.settle();
    size_t before = count_strokes(*b.w);
    b.feed(pointer(1, Phase::Down, 210, 110, Source::Pencil));
    b.feed(pointer(1, Phase::Move, 230, 120, Source::Pencil));
    b.feed(pointer(1, Phase::Up, 230, 120, Source::Pencil));
    b.settle();
    REQUIRE(count_strokes(*b.w) == before + 1);
    Id stroke;
    b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) {
        if (b.w->parent(id) == artifact) stroke = id;
    });
    REQUIRE(stroke);
    WorldPlacement before_move = *b.w->get<WorldPlacement>(stroke);
    Placement moved = *b.w->get<Placement>(artifact);
    moved.pos.x += 50;
    b.w->set(artifact, moved);
    b.settle();
    const WorldPlacement* after_move = b.w->get<WorldPlacement>(stroke);
    REQUIRE(after_move);
    CHECK(after_move->pos.x - before_move.pos.x == doctest::Approx(50));

    Vec3d camera = b.w->get<ViewState>(b.viewer)->camera;
    size_t strokes = count_strokes(*b.w);
    b.feed(pointer(2, Phase::Down, 260, 110, Source::Finger));
    b.feed(pointer(2, Phase::Move, 300, 110, Source::Finger));
    b.feed(pointer(2, Phase::Up, 300, 110, Source::Finger));
    CHECK(count_strokes(*b.w) == strokes);
    CHECK(b.w->get<ViewState>(b.viewer)->camera.x != camera.x);
}

TEST_CASE("ink: Pencil over video without Inkable bubbles to the board") {
    Board b;
    Id video_element = b.box(300, 100, 100, 100);
    b.w->set(video_element, video::Video{});
    CHECK_FALSE(b.w->has<Inkable>(video_element));
    b.settle();
    size_t before = count_strokes(*b.w);
    b.feed(pointer(1, Phase::Down, 350, 150, Source::Pencil));
    b.feed(pointer(1, Phase::Move, 360, 155, Source::Pencil));
    b.feed(pointer(1, Phase::Up, 360, 155, Source::Pencil));
    b.settle();
    REQUIRE(count_strokes(*b.w) == before + 1);
    Id annotation;
    b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) {
        if (b.w->parent(id) == b.root) annotation = id;
    });
    REQUIRE(annotation);
    CHECK(b.w->parent(annotation) == b.root);
    CHECK(b.w->parent(annotation) != video_element);
    CHECK(b.hit(355, 152, Source::Pencil) == std::vector<Id>{annotation});
}

TEST_CASE("interactions: a drag claims its hold at touch-down, starts past the slop, and writes Placement in the parent's space") {
    Board b;
    Placement pp;
    pp.pos = {100, 0, 0};
    pp.scale = {2, 2, 1};
    Id parent = b.w->create(b.root);
    b.w->set(parent, pp);
    Id e = b.box(0, 0, 10, 10, parent);
    b.w->set(e, Draggable{});
    b.settle();
    b.feed(pointer(1, Phase::Down, 105, 5));
    REQUIRE(b.holds.holds.size() == 1);
    CHECK(b.holds.holds[1].element == e);
    CHECK(b.holds.holds[1].writes == std::vector<TypeId>{b.w->type<Placement>()});
    b.feed(pointer(1, Phase::Move, 110, 5));
    CHECK(b.pos(e).x == 0);
    CHECK(b.phases.empty());
    b.feed(pointer(1, Phase::Move, 145, 5));
    CHECK(b.pos(e).x == doctest::Approx(20));
    b.feed(pointer(1, Phase::Up, 145, 25));
    CHECK(b.pos(e).y == doctest::Approx(10));
    CHECK(b.stages(e) == std::vector<Stage>{Stage::Began, Stage::Changed, Stage::Changed, Stage::Ended});
    CHECK(b.holds.ended == std::vector<uint64_t>{1});
    CHECK(b.phases[0].second.viewer == b.viewer);
}

TEST_CASE("interactions: limits, snapping and axes are the holder's own checks") {
    Draggable d;
    d.axes = kAxisX;
    d.snap = {10, 10};
    d.min = {0, 0};
    d.max = {50, 50};
    Vec2d p = constrain(d, {5, 5}, {23, 40});
    CHECK(p.x == 20);
    CHECK(p.y == 5);
    CHECK(constrain(d, {5, 5}, {97, 0}).x == 50);
    Resizable r;
    r.min_scale = {0.5f, 0.5f};
    r.max_scale = {3, 3};
    r.snap = 0.25f;
    Vec2 s = constrain(r, {1, 1}, {1.3f, 9});
    CHECK(s.x == doctest::Approx(1.25));
    CHECK(s.y == 3);
    Rotatable t;
    t.snap = float(M_PI / 4);
    t.max_angle = 1;
    CHECK(constrain(t, 0.5f) == doctest::Approx(M_PI / 4));
    CHECK(constrain(t, 2.0f) == 1);

    Board b;
    Id e = b.box(100, 0, 10, 10);
    Draggable grid;
    grid.snap = {10, 10};
    grid.min = {100, 0};
    grid.max = {130, 30};
    b.w->set(e, grid);
    b.settle();
    b.drag(1, {105, 5}, {198, 27});
    CHECK(b.pos(e).x == 130);
    CHECK(b.pos(e).y == 20);
}

TEST_CASE("interactions: resize is a drag on a handle that scales the handle's parent about its anchor") {
    Board b;
    Id target = b.box(0, 0, 100, 100);
    Id handle = b.box(100, 100, 10, 10, target);
    Resizable r;
    b.w->set(handle, r);
    b.settle();
    b.drag(1, {105, 105}, {205, 205});
    const Placement* p = b.w->get<Placement>(target);
    CHECK(p->scale.x == doctest::Approx(205.0 / 105.0));
    CHECK(p->scale.y == doctest::Approx(205.0 / 105.0));
    CHECK(p->pos.x == 0);
    CHECK(b.holds.holds[1].element == handle);
    CHECK(b.holds.holds[1].target == target);
    REQUIRE(!b.phases.empty());
    CHECK(b.phases[0].first == target);
    CHECK(b.phases[0].second.handle == handle);
    CHECK(b.phases[0].second.kind == GestureKind::Resize);

    Id other = b.box(500, 0, 100, 100);
    Id corner = b.box(-10, -10, 10, 10, other);
    r.anchor = {100, 100};
    r.max_scale = {1.5f, 1.5f};
    b.w->set(corner, r);
    b.settle();
    b.drag(2, {495, -5}, {395, -105});
    p = b.w->get<Placement>(other);
    CHECK(p->scale.x == doctest::Approx(1.5));
    CHECK(p->pos.x == doctest::Approx(500 - 50));
}

TEST_CASE("interactions: rotate is a drag on a handle that turns the handle's parent about its pivot, snapped") {
    Board b;
    Id target = b.box(0, 0, 100, 10);
    Id handle = b.box(100, 0, 10, 10, target);
    Rotatable r;
    r.snap = float(M_PI / 4);
    b.w->set(handle, r);
    b.settle();
    b.drag(1, {105, 5}, {5, 105});
    const Placement* p = b.w->get<Placement>(target);
    CHECK(angle_of(p->rot) == doctest::Approx(M_PI / 2));
    CHECK(p->pos.x == doctest::Approx(0).epsilon(1e-6));
    CHECK(b.phases.back().second.stage == Stage::Ended);
    CHECK(b.phases.back().second.kind == GestureKind::Rotate);
}

TEST_CASE("interactions: unchangeable targets bubble; refused or ended holds stop an active drag") {
    Board b;
    Id e = b.box(0, 0, 10, 10);
    b.w->set(e, Draggable{});
    b.settle();
    Vec3d camera = b.w->get<ViewState>(b.viewer)->camera;
    b.router->may_change = [&](World&, Id x) { return x != e; };
    b.drag(1, {5, 5}, {50, 5});
    CHECK(b.holds.holds.empty());
    CHECK(b.stages(e).empty());
    CHECK(b.pos(e).x == 0);
    CHECK(b.w->get<ViewState>(b.viewer)->camera.x != camera.x);

    b.router->may_change = {};
    b.phases.clear();
    b.holds.next = HoldState::Pending;
    b.feed(pointer(2, Phase::Down, 5, 5));
    b.feed(pointer(2, Phase::Move, 50, 5));
    CHECK(b.pos(e).x == doctest::Approx(45));
    b.holds.refuse(1);
    b.feed(pointer(2, Phase::Move, 60, 5));
    b.feed(pointer(2, Phase::Up, 60, 5));
    CHECK(b.pos(e).x == 0);
    CHECK(b.stages(e) == std::vector<Stage>{Stage::Began, Stage::Changed, Stage::Refused});

    b.phases.clear();
    b.holds.next = HoldState::Granted;
    b.feed(pointer(3, Phase::Down, 5, 5));
    b.feed(pointer(3, Phase::Move, 50, 5));
    b.holds.holds[2].state = HoldState::Ended;
    b.router->tick(0);
    b.w->dispatch();
    b.feed(pointer(3, Phase::Move, 70, 5));
    CHECK(b.pos(e).x == doctest::Approx(45));
    CHECK(b.stages(e) == std::vector<Stage>{Stage::Began, Stage::Changed, Stage::Cancelled});
}

TEST_CASE("interactions: a hold claimed at touch-down is given up when another gesture wins the touch") {
    Board b;
    Id e = b.box(0, 0, 10, 10);
    b.w->set(e, Draggable{});
    Gestures g;
    g.kinds = gesture_bit(GestureKind::Tap);
    b.w->set(e, g);
    b.settle();
    b.feed(pointer(1, Phase::Down, 5, 5));
    b.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(b.holds.cancelled == std::vector<uint64_t>{1});
    CHECK(b.phases.empty());
    CHECK(b.raised<Tap>().size() == 1);
    CHECK(b.raised_count() == 1);
}

TEST_CASE("interactions: a response that runs on the node takes no hold and raises the gesture's own event, here also for an entity in another machine's tree") {
    Board b;
    const Id theirs = b.box(0, 0, 10, 10, b.other_machine());
    Draggable d;
    d.runs = RunsOn::Node;
    b.w->set(theirs, d);
    const Id card = b.box(200, 0, 100, 100);
    const Id corner = b.box(100, 100, 10, 10, card);
    Resizable r;
    r.runs = RunsOn::Node;
    b.w->set(corner, r);
    const Id turner = b.box(-20, 0, 10, 10, card);
    Rotatable t;
    t.runs = RunsOn::Node;
    b.w->set(turner, t);
    b.settle();
    b.drag(1, {5, 5}, {50, 5});
    b.drag(2, {305, 105}, {355, 115});
    b.drag(3, {185, 5}, {185, 55});
    CHECK(b.holds.holds.empty());
    CHECK(b.phases.empty());
    CHECK(b.pos(theirs).x == 0);
    CHECK(b.pos(card).x == 200);
    const std::vector<Stage> whole{Stage::Began, Stage::Changed, Stage::Ended};
    REQUIRE(stages_of(b.raised<Drag>()) == whole);
    CHECK(b.raised<Drag>()[2].first == theirs);
    CHECK(b.raised<Drag>()[2].second.at.x == 50);
    CHECK(b.raised<Drag>()[2].second.translation.x == 45);
    REQUIRE(stages_of(b.raised<Resize>()) == whole);
    CHECK(b.raised<Resize>()[2].first == corner);
    CHECK(b.raised<Resize>()[2].second.translation.y == 10);
    REQUIRE(stages_of(b.raised<Rotate>()) == whole);
    CHECK(b.raised<Rotate>()[2].first == turner);
    CHECK(b.raised<Rotate>()[2].second.at.y == 55);
    CHECK(b.raised_count() == 9);
}

TEST_CASE("held: an entity a finger drags, resizes or turns carries the viewer of its iPad from when that begins until it ends, is cancelled or is refused") {
    struct Touch {
        Id target;
        Vec2d at;
        Stage last;
    };
    Board b;
    const Id dragged = b.box(0, 0, 100, 100);
    b.w->set(dragged, Draggable{});
    const Id resized = b.box(300, 0, 100, 100);
    const Id corner = b.box(100, 100, 10, 10, resized);
    b.w->set(corner, Resizable{});
    const Id turned = b.box(0, 300, 100, 100);
    b.w->set(b.box(100, 0, 10, 10, turned), Rotatable{});
    b.settle();
    PointerId finger = 0;
    for (const Touch& t : {Touch{dragged, {50, 50}, Stage::Ended}, Touch{resized, {405, 105}, Stage::Cancelled}, Touch{turned, {105, 305}, Stage::Refused}}) {
        ++finger;
        CAPTURE(finger);
        b.feed(pointer(finger, Phase::Down, t.at.x, t.at.y));
        b.feed(pointer(finger, Phase::Move, t.at.x + 5, t.at.y));
        CHECK_FALSE(b.w->has<Held>(t.target));
        b.feed(pointer(finger, Phase::Move, t.at.x + 30, t.at.y));
        REQUIRE(b.w->has<Held>(t.target));
        CHECK(b.w->get<Held>(t.target)->viewer == b.viewer);
        if (t.last == Stage::Refused) b.holds.refuse(finger);
        const Phase phase = t.last == Stage::Ended ? Phase::Up : t.last == Stage::Cancelled ? Phase::Cancel : Phase::Move;
        b.feed(pointer(finger, phase, t.at.x + 40, t.at.y));
        CHECK(b.stages(t.target).back() == t.last);
        CHECK_FALSE(b.w->has<Held>(t.target));
    }
    CHECK_FALSE(b.w->has<Held>(corner));
}

TEST_CASE("held: what fingers drag, resize and turn while they rest is marked again once the mark is off, and one that another iPad's finger took is let go") {
    struct Touch {
        Id target;
        Vec2d at;
    };
    Board b;
    const Id dragged = b.box(0, 0, 100, 100), resized = b.box(300, 0, 100, 100), turned = b.box(0, 300, 100, 100);
    b.w->set(dragged, Draggable{});
    b.w->set(resized, Draggable{});
    b.w->set(b.box(100, 100, 10, 10, resized), Resizable{});
    b.w->set(b.box(100, 0, 10, 10, turned), Rotatable{});
    b.settle();
    PointerId finger = 0;
    const auto hold = [&](Vec2d at) {
        b.feed(pointer(++finger, Phase::Down, at.x, at.y));
        b.feed(pointer(finger, Phase::Move, at.x + 30, at.y));
    };
    const auto held_here = [&](Id e) { return b.w->has<Held>(e) && b.w->get<Held>(e)->viewer == b.viewer; };
    const auto next_step = [&] {
        b.router->tick(0);
        b.w->dispatch();
    };
    hold({50, 50});
    hold({405, 105});
    hold({105, 305});
    for (Id e : {dragged, resized, turned}) {
        CAPTURE(e.v);
        REQUIRE(held_here(e));
        b.w->remove<Held>(e);
        next_step();
        CHECK(held_here(e));
    }

    const Id other = b.w->create();
    b.w->set(dragged, Held{other});
    next_step();
    CHECK(b.stages(dragged).back() == Stage::Cancelled);
    CHECK(b.w->get<Held>(dragged)->viewer == other);
}

TEST_CASE("held: a second finger on a thing is refused, which takes the mark off, and the first one's rest puts it back") {
    Rig r;
    LocalHolds holds{*r.w};
    install(*r.router, holds);
    std::vector<Stage> stages;
    r.w->on<Interaction>([&](World&, Id, const Interaction& e) { stages.push_back(e.stage); });
    const Id card = r.box(0, 0, 100, 100);
    r.w->set(card, Draggable{});
    r.w->set(r.box(100, 100, 10, 10, card), Resizable{});
    r.settle();
    const auto next_step = [&] {
        r.router->tick(0);
        r.w->dispatch();
    };
    r.feed(pointer(1, Phase::Down, 105, 105));
    r.feed(pointer(1, Phase::Move, 135, 105));
    REQUIRE(r.w->has<Held>(card));
    next_step();

    r.feed(pointer(2, Phase::Down, 50, 50));
    r.feed(pointer(2, Phase::Move, 80, 50));
    CHECK(stages.back() == Stage::Refused);
    CHECK_FALSE(r.w->has<Held>(card));
    CHECK(r.w->get<Placement>(card)->pos.x == 0);

    next_step();
    REQUIRE(r.w->has<Held>(card));
    CHECK(r.w->get<Held>(card)->viewer == r.viewer);
    r.feed(pointer(1, Phase::Up, 145, 105));
    CHECK(stages.back() == Stage::Ended);
    CHECK_FALSE(r.w->has<Held>(card));
}

TEST_CASE("held: the mark syncs, and is neither copied with its entity nor saved") {
    ScratchDir dir;
    Board b;
    CHECK((b.w->store().type(b.w->type<Held>()).flags & kTypeNoSync) == 0);
    Id e;
    {
        save::Saver saver(*b.w, dir.path, 1);
        e = b.box(0, 0, 10, 10);
        b.w->set(e, Held{b.viewer});
        CHECK_FALSE(b.w->has<Held>(b.w->copy(e)));
        b.settle();
        saver.flush();
    }
    const save::Loaded saved = save::load(dir.path, size_t(1) << 30);
    REQUIRE(saved.world);
    CHECK(saved.world->has<Placement>(e));
    CHECK_FALSE(saved.world->has<Held>(e));
}

TEST_CASE("erasers: an object eraser deletes the Erasable elements on its path and leaves the rest") {
    Board b;
    Id gone = b.box(0, 0, 10, 10);
    b.w->set(gone, Erasable{});
    Id stays = b.box(40, 0, 10, 10);
    Id locked = b.box(80, 0, 10, 10);
    b.w->set(locked, Erasable{});
    Id away = b.box(0, 100, 10, 10);
    b.w->set(away, Erasable{});
    b.tool(true);
    b.settle();
    b.router->may_change = [&](World&, Id x) { return x != locked; };
    b.drag(1, {5, 5}, {95, 5}, Source::Pencil);
    CHECK_FALSE(b.w->alive(gone));
    CHECK(b.w->alive(stays));
    CHECK(b.w->alive(locked));
    CHECK(b.w->alive(away));
    CHECK(b.stages(locked) == std::vector<Stage>{Stage::Refused});
    CHECK(count_strokes(*b.w) == 0);
    CHECK(b.holds.ended.size() == 1);
}

TEST_CASE("erasers: ready-made ink is Erasable by default, so an object eraser deletes it with no agent code") {
    Board b;
    std::vector<ink::Sample> line;
    for (int i = 0; i <= 30; ++i) line.push_back({float(i) * 3, 5, 0.5f, float(i) * 1000.f / 240.f});
    Id made = ink::create(*b.w, line, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    Id drawn = ink::begin(*b.w, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    for (Id s : {made, drawn}) {
        const Erasable* e = b.w->get<Erasable>(s);
        REQUIRE(e);
        CHECK(e->whole == 1);
        CHECK(e->cut == 1);
    }
    b.tool(true);
    b.settle();
    b.drag(1, {45, -10}, {45, 20}, Source::Pencil);
    CHECK_FALSE(b.w->alive(made));
}

TEST_CASE("erasers: a partial eraser raises a cut on each Erasable entity it reaches, here also for one in another machine's tree") {
    Board b;
    Id mine = b.box(0, 0, 10, 10);
    b.w->set(mine, Erasable{});
    Id theirs = b.in_other_tree(40, 0);
    b.tool(false);
    b.settle();
    b.drag(1, {5, 5}, {45, 5}, Source::Pencil);
    REQUIRE(!b.cuts.empty());
    CHECK(b.cuts[0].first == mine);
    CHECK(b.cuts[0].second.viewer == b.viewer);
    CHECK(b.w->alive(mine));
    CHECK(std::any_of(b.cuts.begin(), b.cuts.end(), [&](auto& c) { return c.first == theirs; }));
}

TEST_CASE("erasers: a partial eraser drawn across this iPad's own stroke splits it into the pieces outside its path") {
    Board b;
    std::vector<ink::Sample> line;
    for (int i = 0; i <= 30; ++i) line.push_back({float(i) * 3, 5, 0.5f, float(i) * 1000.f / 240.f});
    Id made = ink::create(*b.w, line, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    b.tool(false);
    b.settle();
    b.drag(1, {45, -10}, {45, 20}, Source::Pencil);
    b.settle();
    REQUIRE(count_strokes(*b.w) == 2);
    CHECK(b.w->alive(made));
    b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke& s) {
        std::vector<ink::Sample> got = ink::samples(*b.w, id);
        CHECK(got.size() == s.nsamples);
        bool left = got.front().x < 45;
        for (const ink::Sample& p : got) CHECK((left ? p.x < 45 : p.x > 45));
    });
}

TEST_CASE("ink: the Pencil starts a stroke at touch-down; fingers draw only without Pencil-only; a winning gesture deletes it") {
    Board b;
    b.feed(pointer(1, Phase::Down, 10, 10, Source::Pencil));
    CHECK(count_strokes(*b.w) == 1);
    for (int i = 1; i <= 20; ++i) b.feed(pointer(1, Phase::Move, 10 + i * 3, 10 + i, Source::Pencil));
    b.feed(pointer(1, Phase::Up, 70, 30, Source::Pencil));
    for (int i = 0; i < 3; ++i) b.settle();
    Id stroke;
    b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke& s) {
        stroke = id;
        CHECK(s.complete);
        CHECK(s.nsamples == 22);
    });
    CHECK(b.w->get<Placement>(stroke)->pos.x == 10);

    b.feed(pointer(2, Phase::Down, 200, 200));
    CHECK(count_strokes(*b.w) == 1);
    b.feed(pointer(2, Phase::Up, 200, 200));

    RouterSettings s = b.router->settings();
    s.pencil_only_draws = false;
    b.router->set_settings(s);
    b.feed(pointer(3, Phase::Down, 300, 300));
    CHECK(count_strokes(*b.w) == 2);
    b.feed(pointer(3, Phase::Move, 310, 300));
    Input second = pointer(4, Phase::Down, 400, 300);
    b.feed(second);
    CHECK(count_strokes(*b.w) == 1);
}

TEST_CASE("ink: with Pencil-only off, a line drawn with one finger stays when the finger lifts, complete and with its samples") {
    Board b;
    b.let_fingers_draw();
    b.feed(pointer(1, Phase::Down, 10, 10));
    for (int i = 1; i <= 20; ++i) b.feed(pointer(1, Phase::Move, 10 + i * 3, 10 + i));
    b.feed(pointer(1, Phase::Up, 70, 30));
    for (int i = 0; i < 3; ++i) b.settle();
    REQUIRE(count_strokes(*b.w) == 1);
    b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke& s) {
        CHECK(s.complete);
        CHECK(s.nsamples == 22);
        CHECK(ink::samples(*b.w, id).size() == 22);
    });
}

TEST_CASE("ink: a Pencil line that starts on an entity asking for a pinch or a rotation stays when the Pencil lifts, complete and with its samples") {
    for (GestureKind kind : {GestureKind::Pinch, GestureKind::Rotate}) {
        CAPTURE(int(kind));
        Board b;
        Id e = b.box(0, 0, 100, 100);
        Gestures g;
        g.kinds = gesture_bit(kind);
        b.w->set(e, g);
        b.settle();
        b.feed(pointer(1, Phase::Down, 10, 10, Source::Pencil));
        for (int i = 1; i <= 20; ++i) b.feed(pointer(1, Phase::Move, 10 + i * 3, 10 + i, Source::Pencil));
        b.feed(pointer(1, Phase::Up, 70, 30, Source::Pencil));
        for (int i = 0; i < 3; ++i) b.settle();
        CHECK(count_strokes(*b.w) == 1);
        b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke& s) {
            CHECK(s.complete);
            CHECK(s.nsamples == 22);
            CHECK(ink::samples(*b.w, id).size() == 22);
        });
    }
}

TEST_CASE("navigation: one finger pans the viewer's camera, two zoom about the board point under them") {
    Board b;
    Input down = pointer(1, Phase::Down, 0, 0);
    down.screen = {400, 300};
    b.feed(down);
    Input move = down;
    move.phase = Phase::Move;
    move.screen = {450, 300};
    b.feed(move);
    CHECK(b.w->get<ViewState>(b.viewer)->camera.x == doctest::Approx(-50));
    move.phase = Phase::Up;
    b.feed(move);

    ViewState v = *b.w->get<ViewState>(b.viewer);
    const Screen* screen = screen_for_view(*b.w, b.viewer);
    REQUIRE(screen);
    Vec2d under = board_point(v, *screen, {400, 300});
    Input a = pointer(2, Phase::Down, 0, 0), c = pointer(3, Phase::Down, 0, 0);
    a.screen = {300, 300};
    c.screen = {500, 300};
    b.feed(a);
    b.feed(c);
    a.phase = c.phase = Phase::Move;
    a.screen = {200, 300};
    c.screen = {600, 300};
    b.feed(a);
    b.feed(c);
    const ViewState* now = b.w->get<ViewState>(b.viewer);
    CHECK(now->zoom == doctest::Approx(2));
    Vec2d still = board_point(*now, *screen, {400, 300});
    CHECK(still.x == doctest::Approx(under.x));
    CHECK(still.y == doctest::Approx(under.y));
}

TEST_CASE("navigation: with Pencil-only off two fingers still zoom, and no stroke is left when a finger comes back and lifts last") {
    Board b;
    b.let_fingers_draw();
    b.feed(pointer(1, Phase::Down, 300, 300));
    b.feed(pointer(2, Phase::Down, 500, 300));
    CHECK(count_strokes(*b.w) == 0);
    b.feed(pointer(1, Phase::Move, 200, 300));
    b.feed(pointer(2, Phase::Move, 600, 300));
    CHECK(b.w->get<ViewState>(b.viewer)->zoom == doctest::Approx(2));
    b.feed(pointer(1, Phase::Up, 200, 300));
    b.feed(pointer(3, Phase::Down, 200, 300));
    b.feed(pointer(2, Phase::Up, 600, 300));
    b.feed(pointer(3, Phase::Up, 200, 300));
    CHECK(count_strokes(*b.w) == 0);
}

TEST_CASE("navigation: rotating a screen rebases an active pan without a jump") {
    Board b;
    Input down = pointer(1, Phase::Down, 400, 300);
    b.feed(down);
    Input move = down;
    move.phase = Phase::Move;
    move.screen = {450, 300};
    b.feed(move);
    CHECK(b.w->get<ViewState>(b.viewer)->camera.x == doctest::Approx(-50));

    Screen rotated = *b.w->get<Screen>(b.screen);
    rotated.size = {600, 800};
    b.w->set(b.screen, rotated);
    b.feed(move);
    CHECK(b.w->get<ViewState>(b.viewer)->camera.x == doctest::Approx(-50));
    move.screen.x = 460;
    b.feed(move);
    CHECK(b.w->get<ViewState>(b.viewer)->camera.x == doctest::Approx(-60));
}

TEST_CASE("gestures: a touch on a node's picture says the step the picture showed then, and one beside it the step on screen") {
    Board b;
    const Id pictured = b.box(0, 0, 100, 100), raw = b.box(200, 0, 100, 100), beside = b.box(400, 0, 100, 100);
    for (Id id : {pictured, beside}) b.w->set(id, Gestures{gesture_bit(GestureKind::Tap)});
    b.raw_input(raw);
    b.settle();
    uint64_t shown = 1000;
    b.router->picture_step = [&](Id id) { return id == beside ? 0 : shown; };
    PointerId finger = 0;
    for (double x : {10.0, 210.0, 410.0}) {
        shown = 1000;
        b.feed(pointer(++finger, Phase::Down, x, 20));
        shown = 1001;
        b.feed(pointer(finger, Phase::Up, x, 20));
    }
    const auto& taps = b.raised<Tap>();
    REQUIRE(taps.size() == 2);
    CHECK(taps[0].first == pictured);
    CHECK(taps[0].second.step == 1000);
    CHECK(taps[1].first == beside);
    CHECK(taps[1].second.step == b.router->screen_step());
    REQUIRE(b.raw.size() == 2);
    CHECK(b.raw[0].second.step == 1000);
    CHECK(b.raw[1].second.step == 1001);
}

TEST_CASE("gestures: each kind an entity asks for raises its own event with its own fields, and no other") {
    Board b;
    const Id e = b.box(0, 0, 400, 400);
    const auto ask = [&](GestureKind kind) {
        b.w->set(e, Gestures{gesture_bit(kind)});
        b.settle();
        b.forget_gestures();
    };
    const auto check_alone = [&](const auto& raised) {
        REQUIRE(!raised.empty());
        CHECK(raised.size() == b.raised_count());
        for (const auto& [entity, event] : raised) {
            CHECK(entity == e);
            CHECK(event.viewer == b.viewer);
            CHECK(event.step == b.router->screen_step());
        }
    };
    const auto tap = [&](PointerId id) {
        b.feed(pointer(id, Phase::Down, 10, 20));
        b.feed(pointer(id, Phase::Up, 10, 20));
    };
    ask(GestureKind::Tap);
    tap(1);
    check_alone(b.raised<Tap>());
    CHECK(b.raised<Tap>().size() == 1);
    CHECK(b.raised<Tap>()[0].second.at.x == 10);
    CHECK(b.raised<Tap>()[0].second.at.y == 20);

    ask(GestureKind::DoubleTap);
    tap(2);
    tap(3);
    check_alone(b.raised<DoubleTap>());
    CHECK(b.raised<DoubleTap>().size() == 1);
    CHECK(b.raised<DoubleTap>()[0].second.at.x == 10);

    ask(GestureKind::LongPress);
    b.feed(pointer(4, Phase::Down, 10, 20));
    b.router->tick(600'000'000);
    b.w->dispatch();
    check_alone(b.raised<LongPress>());
    b.feed(pointer(4, Phase::Up, 10, 20));
    CHECK(b.raised<LongPress>().size() == 1);
    CHECK(b.raised<LongPress>()[0].second.at.x == 10);

    ask(GestureKind::Drag);
    b.drag(5, {10, 20}, {50, 80});
    check_alone(b.raised<Drag>());
    CHECK(stages_of(b.raised<Drag>()) == std::vector<Stage>{Stage::Began, Stage::Changed, Stage::Ended});
    CHECK(b.raised<Drag>().back().second.at.x == 50);
    CHECK(b.raised<Drag>().back().second.translation.x == 40);
    CHECK(b.raised<Drag>().back().second.translation.y == 60);

    b.w->set(e, HandlesGestures{gesture_bit(GestureKind::Navigate)});
    const auto two_fingers = [&](PointerId first, Vec2d to) {
        b.feed(pointer(first, Phase::Down, 100, 100));
        b.feed(pointer(first + 1, Phase::Down, 200, 100));
        b.feed(pointer(first + 1, Phase::Move, to.x, to.y));
        b.feed(pointer(first + 1, Phase::Up, to.x, to.y));
        b.feed(pointer(first, Phase::Up, 100, 100));
    };
    ask(GestureKind::Pinch);
    two_fingers(6, {300, 100});
    check_alone(b.raised<Pinch>());
    CHECK(b.raised<Pinch>().front().second.stage == Stage::Began);
    CHECK(b.raised<Pinch>().back().second.stage == Stage::Ended);
    CHECK(b.raised<Pinch>().back().second.scale == doctest::Approx(2));

    ask(GestureKind::Rotate);
    two_fingers(8, {100, 200});
    check_alone(b.raised<Rotate>());
    CHECK(b.raised<Rotate>().front().second.stage == Stage::Began);
    CHECK(b.raised<Rotate>().back().second.stage == Stage::Ended);
    CHECK(b.raised<Rotate>().back().second.rotation == doctest::Approx(M_PI / 2));
}

TEST_CASE("gestures: taps, double taps and long presses, as events on the entity") {
    Board b;
    Id e = b.box(0, 0, 10, 10);
    Gestures g;
    g.kinds = gesture_bit(GestureKind::Tap) | gesture_bit(GestureKind::DoubleTap);
    b.w->set(e, g);
    b.settle();
    auto at = [](PointerId id, Phase ph, uint64_t ms) {
        Input in = pointer(id, ph, 5, 5);
        in.time_ns = ms * 1'000'000;
        return in;
    };
    b.feed(at(1, Phase::Down, 0));
    b.feed(at(1, Phase::Up, 50));
    b.feed(at(2, Phase::Down, 150));
    b.feed(at(2, Phase::Up, 200));
    CHECK(b.raised<DoubleTap>().size() == 1);
    CHECK(b.raised_count() == 1);

    b.forget_gestures();
    b.feed(at(3, Phase::Down, 1000));
    b.feed(at(3, Phase::Up, 1050));
    CHECK(b.raised_count() == 0);
    b.router->tick(1500'000'000);
    b.w->dispatch();
    CHECK(b.raised<Tap>().size() == 1);
    CHECK(b.raised_count() == 1);

    b.forget_gestures();
    g.kinds = gesture_bit(GestureKind::LongPress);
    b.w->set(e, g);
    b.settle();
    b.feed(at(4, Phase::Down, 2000));
    b.router->tick(2300'000'000);
    CHECK(b.raised_count() == 0);
    b.router->tick(2600'000'000);
    b.w->dispatch();
    CHECK(b.raised<LongPress>().size() == 1);
    CHECK(b.raised_count() == 1);
}

TEST_CASE("gestures: with Pencil-only off, one finger's tap on an entity that asks for taps is a tap and leaves no stroke") {
    Board b;
    b.let_fingers_draw();
    Id e = b.box(0, 0, 10, 10);
    Gestures g;
    g.kinds = gesture_bit(GestureKind::Tap);
    b.w->set(e, g);
    b.settle();
    b.feed(pointer(1, Phase::Down, 5, 5));
    CHECK(count_strokes(*b.w) == 1);
    b.feed(pointer(1, Phase::Up, 5, 5));
    REQUIRE(b.raised<Tap>().size() == 1);
    CHECK(b.raised<Tap>()[0].first == e);
    CHECK(b.raised_count() == 1);
    CHECK(count_strokes(*b.w) == 0);
}

TEST_CASE("gestures: one tap on an entity that asks only for double taps raises nothing") {
    Board b;
    Id e = b.box(0, 0, 10, 10);
    Gestures g;
    g.kinds = gesture_bit(GestureKind::DoubleTap);
    b.w->set(e, g);
    b.settle();
    b.feed(pointer(1, Phase::Down, 5, 5));
    b.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(b.raised_count() == 0);
}

TEST_CASE("gestures: a pinch on an element that keeps board navigation out reports its scale") {
    Board b;
    Id e = b.box(0, 0, 400, 400);
    Gestures g;
    g.kinds = gesture_bit(GestureKind::Pinch);
    b.w->set(e, g);
    b.w->set(e, HandlesGestures{gesture_bit(GestureKind::Navigate)});
    b.settle();
    b.feed(pointer(1, Phase::Down, 100, 100));
    b.feed(pointer(2, Phase::Down, 200, 100));
    b.feed(pointer(2, Phase::Move, 300, 100));
    REQUIRE(!b.raised<Pinch>().empty());
    CHECK(b.raised<Pinch>().front().second.stage == Stage::Began);
    CHECK(b.raised<Pinch>().back().second.scale == doctest::Approx(2));
    CHECK(b.raised_count() == b.raised<Pinch>().size());
    CHECK(b.w->get<ViewState>(b.viewer)->zoom == 1);
}

TEST_CASE("gestures: with Pencil-only off, two fingers' pinch on an entity that keeps board navigation out reports its scale and leaves no stroke") {
    Board b;
    b.let_fingers_draw();
    Id e = b.box(0, 0, 400, 400);
    Gestures g;
    g.kinds = gesture_bit(GestureKind::Pinch);
    b.w->set(e, g);
    b.w->set(e, HandlesGestures{gesture_bit(GestureKind::Navigate)});
    b.settle();
    b.feed(pointer(1, Phase::Down, 100, 100));
    b.feed(pointer(2, Phase::Down, 200, 100));
    b.feed(pointer(2, Phase::Move, 300, 100));
    b.feed(pointer(2, Phase::Up, 300, 100));
    b.feed(pointer(1, Phase::Up, 100, 100));
    REQUIRE(!b.raised<Pinch>().empty());
    CHECK(b.raised<Pinch>().front().second.stage == Stage::Began);
    CHECK(b.raised<Pinch>().back().second.stage == Stage::Ended);
    CHECK(b.raised<Pinch>().back().second.scale == doctest::Approx(2));
    CHECK(b.w->get<ViewState>(b.viewer)->zoom == 1);
    CHECK(count_strokes(*b.w) == 0);
}

TEST_CASE("escape: a finger swiped in from the left edge leaves anything, raising Escape on the viewer; the Pencil still draws there") {
    Board b;
    Id game = b.box(0, 0, 800, 600);
    b.w->add<Inkable>(game);
    b.w->set(game, HandlesGestures{HandlesGestures::All});
    b.settle();
    b.feed(pointer(1, Phase::Down, 300, 300));
    b.feed(pointer(2, Phase::Down, 200, 300));
    b.feed(pointer(2, Phase::Move, 20, 300));
    b.feed(pointer(3, Phase::Down, 5, 100, Source::Pencil));
    b.feed(pointer(3, Phase::Move, 150, 100, Source::Pencil));
    b.feed(pointer(4, Phase::Down, 10, 400));
    b.feed(pointer(4, Phase::Move, 40, 300));
    CHECK(b.raised_count() == 0);
    b.feed(pointer(5, Phase::Down, 10, 200));
    b.feed(pointer(5, Phase::Move, 100, 210));
    REQUIRE(b.raised<Escape>().size() == 1);
    CHECK(b.raised<Escape>()[0].first == b.viewer);
    CHECK(b.raised_count() == 1);
    std::vector<Phase> seen = b.raw_phases(game);
    CHECK(std::count(seen.begin(), seen.end(), Phase::Cancel) == 5);
    b.feed(pointer(1, Phase::Move, 310, 300));
    CHECK(b.raw_phases(game).size() == seen.size());
}

TEST_CASE("holds: on one device, a hold is granted and writes only its listed components; one code refuses is refused") {
    auto w = test_world(kIPad, size_t(1) << 30);
    board::Library lib(*w);
    Id root = lib.open();
    Id mine = w->create(root);
    w->set(mine, Placement{});
    Id theirs = w->create(root);
    w->set(theirs, Placement{});
    LocalHolds holds(*w, [&](World&, Id e) { return e != theirs; });
    TypeId place = w->type<Placement>();
    uint64_t h = holds.claim(mine, mine, std::span<const TypeId>(&place, 1));
    CHECK(holds.state(h) == HoldState::Granted);
    Placement p;
    p.pos = {3, 4, 0};
    CHECK(holds.write(h, place, &p));
    CHECK(w->get<Placement>(mine)->pos.x == 3);
    Bounds bounds;
    CHECK_FALSE(holds.write(h, w->type<Bounds>(), &bounds));
    holds.end(h);
    CHECK(holds.state(h) == HoldState::Ended);
    CHECK(holds.state(holds.claim(theirs, theirs, std::span<const TypeId>(&place, 1))) == HoldState::Refused);
    std::vector<uint64_t> listed{w->type<Bounds>()};
    Hash128 list = w->payloads().put(listed.data(), listed.size() * sizeof(uint64_t), w->step_number());
    CHECK(held_components(*w, list, place) == std::vector<TypeId>{w->type<Bounds>()});
    CHECK(held_components(*w, {}, place) == std::vector<TypeId>{place});
    CHECK(held_components(*w, {}, kNoType).empty());
}

TEST_CASE("machine board: on an iPad what nothing else takes goes to its board element: ink, pan, erasers, keys with no focus and an unpositioned Pencil tap") {
    OnIPad b;
    b.feed(pointer(1, Phase::Down, 10, 10, Source::Pencil));
    b.feed(pointer(1, Phase::Move, 60, 10, Source::Pencil));
    b.feed(pointer(1, Phase::Up, 60, 10, Source::Pencil));
    REQUIRE(count_strokes(*b.w) == 1);
    b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) { CHECK(b.w->parent(id) == b.board); });

    // An element under the board that handles no finger: its touch goes up to the board and no further.
    b.box(200, 200, 50, 50, b.board);
    b.raw_input(b.root);
    b.settle();
    b.raw.clear();
    b.feed(pointer(2, Phase::Down, 220, 220));
    b.feed(pointer(2, Phase::Move, 270, 220));
    b.feed(pointer(2, Phase::Up, 270, 220));
    CHECK(b.w->get<ViewState>(b.viewer)->camera.x == doctest::Approx(-50));
    CHECK(b.raw.empty());

    const Id gone = b.box(400, 0, 10, 10, b.board);
    b.w->set(gone, Erasable{});
    b.tool(true);
    b.settle();
    b.drag(3, {380, 5}, {430, 5}, Source::Pencil);
    CHECK_FALSE(b.w->alive(gone));

    b.bind(Source::Keyboard, InputBindingTarget::Focus);
    b.raw.clear();
    b.feed(key(4, Phase::Down));
    REQUIRE(b.raw.size() == 1);
    CHECK(b.raw[0].first == b.board);
    Input tap;
    tap.kind = Kind::PencilTap;
    tap.source = source_id(Source::Pencil);
    b.feed(tap);
    REQUIRE(b.raw.size() == 2);
    CHECK(b.raw[1].first == b.board);
}
