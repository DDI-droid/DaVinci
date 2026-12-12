#include <doctest/doctest.h>

#include <cmath>
#include <set>

#include "davinci/lib/ink_interact.hpp"
#include "input_rig.hpp"

using namespace input_rig;

namespace rv {
struct TagA {};
} // namespace rv
DV_TAG(rv::TagA)
DV_SPARSE(rv::TagA)

namespace {

size_t kids(Rig& r) {
    size_t n = 0;
    for (Handle c : r.w->store().kids(r.w->handle(r.root))) {
        (void)c;
        ++n;
    }
    return n;
}

// LocalHolds that also counts the holds still open.
struct CountingHolds : Holds {
    LocalHolds inner;
    std::set<uint64_t> open;
    explicit CountingHolds(World& w) : inner(w) {}
    uint64_t claim(Id e, Id t, std::span<const TypeId> w) override {
        uint64_t h = inner.claim(e, t, w);
        open.insert(h);
        return h;
    }
    HoldState state(uint64_t h) override { return inner.state(h); }
    bool write(uint64_t h, TypeId t, const void* v) override { return inner.write(h, t, v); }
    void end(uint64_t h) override {
        open.erase(h);
        inner.end(h);
    }
    void cancel(uint64_t h) override {
        open.erase(h);
        inner.cancel(h);
    }
};

// A board with the library's recognizers, ink included.
struct Library : Rig {
    LocalHolds holds{*w};
    ink_input::Settings ink;
    explicit Library(ink_input::Settings s = {}) : ink(std::move(s)) {
        install(*router, holds);
        ink_input::install(*router, holds, ink);
    }
};

void swipe_escape(Rig& r, PointerId id) {
    r.feed(pointer(id, Phase::Down, 5, 50));
    r.feed(pointer(id, Phase::Move, 120, 50));
}

bool escaped(Rig& r) {
    for (auto& [e, g] : r.gestures)
        if (g.kind == GestureKind::Escape) return true;
    return false;
}

std::vector<Input> all_out(Rig& r) {
    std::span<const Input> kept = r.router->outgoing().after(0);
    return {kept.begin(), kept.end()};
}

} // namespace

TEST_CASE("review P13: content that loads while a touch waits is hit where it arrived") {
    Library r;
    bool ready = false;
    r.router->loaded = [&](const Box2&) { return ready; };
    r.feed(pointer(1, Phase::Down, 50, 50, Source::Pencil));
    Id e = r.box(0, 0, 100, 100);
    r.raw_input(e);
    r.settle();
    r.settle();
    ready = true;
    r.router->tick(0);
    r.w->dispatch();
    CHECK(r.raw_phases(e).size() == 1);
}

TEST_CASE("review P1: escape cancels a touch waiting for content, so it never replays") {
    Library r;
    Id canvas = r.box(250, 0, 100, 100);
    r.settle();
    bool ready = false;
    r.router->loaded = [&](const Box2& b) { return ready || b.max.x < 200; };
    r.feed(pointer(1, Phase::Down, 300, 50, Source::Pencil));
    swipe_escape(r, 2);
    REQUIRE(escaped(r));
    r.feed(pointer(1, Phase::Move, 310, 60, Source::Pencil));
    r.feed(pointer(1, Phase::Up, 310, 60, Source::Pencil));
    size_t before = kids(r);
    ready = true;
    r.router->tick(0);
    r.w->dispatch();
    CHECK(kids(r) == before);
    CHECK(r.raw_phases(canvas).empty());
}

TEST_CASE("review P12: escape ends a touch the node resolves with one cancel, and nothing after it") {
    Library r;
    r.router->loaded = [&](const Box2& b) { return b.max.x < 200; };
    r.feed(pointer(1, Phase::Down, 300, 50, Source::Pencil));
    for (uint64_t i = 0; i <= r.lib.picking().history_steps(); ++i) r.settle();
    r.router->tick(0);
    REQUIRE(all_out(r).size() == 1);
    swipe_escape(r, 2);
    REQUIRE(escaped(r));
    r.feed(pointer(1, Phase::Move, 310, 60, Source::Pencil));
    r.feed(pointer(1, Phase::Up, 310, 60, Source::Pencil));
    auto out = all_out(r);
    REQUIRE(out.size() == 2);
    CHECK(out[1].phase == Phase::Cancel);
    CHECK((out[1].flags & kResolve));
}

TEST_CASE("review: escape also cancels a held double-tap arena, so taps across it never pair") {
    Library r;
    Id e = r.box(100, 100, 50, 50);
    Gestures g;
    g.kinds = gesture_bit(GestureKind::Tap) | gesture_bit(GestureKind::DoubleTap);
    r.w->set(e, g);
    r.settle();
    r.feed(pointer(1, Phase::Down, 120, 120));
    r.feed(pointer(1, Phase::Up, 120, 120));
    swipe_escape(r, 2);
    r.feed(pointer(2, Phase::Up, 120, 50));
    r.feed(pointer(3, Phase::Down, 120, 120));
    r.feed(pointer(3, Phase::Up, 120, 120));
    for (auto& [id, gg] : r.gestures) CHECK(gg.kind != GestureKind::DoubleTap);
}

TEST_CASE("review P11: a touch waiting for content goes to the node by the clock while the board step stalls") {
    Rig r;
    r.router->loaded = [&](const Box2&) { return false; };
    r.feed(pointer(1, Phase::Down, 300, 50, Source::Pencil));
    r.router->tick(0);
    CHECK(all_out(r).empty());
    for (int i = 1; i < 100; ++i) r.router->tick(uint64_t(i) * 1'000'000'000ull);
    CHECK(all_out(r).size() == 1);
}

TEST_CASE("review High 3: a touch never waits longer than the node's hit history") {
    Rig r;
    HitHistory h;
    h.steps = 3;
    r.w->set(r.root, h);
    r.settle();
    r.router->loaded = [&](const Box2&) { return false; };
    r.feed(pointer(1, Phase::Down, 300, 50, Source::Pencil));
    for (int i = 0; i < 2; ++i) r.settle();
    r.router->tick(0);
    CHECK(all_out(r).empty());
    r.settle();
    r.router->tick(0);
    CHECK(all_out(r).size() == 1);
}

TEST_CASE("review P2: a squeeze's Down and Up reach the same element, and its action is released there") {
    Rig r;
    Id a = r.box(0, 0, 100, 100);
    r.raw_input(a);
    r.box(200, 0, 100, 100);
    r.settle();
    Input s;
    s.kind = Kind::PencilSqueeze;
    s.source = source_id(Source::Pencil);
    s.flags = kPositioned;
    s.phase = Phase::Down;
    s.at = {50, 50};
    r.feed(s);
    s.phase = Phase::Up;
    s.at = {250, 50};
    r.feed(s);
    REQUIRE(r.raw.size() == 2);
    CHECK(r.raw[0].first == a);
    CHECK(r.raw[1].first == a);
}

TEST_CASE("review P3: a key held while focus moves is released where it went, and its late Up goes nowhere") {
    Rig r;
    Id a = r.box(0, 0, 10, 10);
    Id b = r.box(20, 0, 10, 10);
    r.bind(Source::Keyboard, InputBindingTarget::Focus);
    r.settle();
    r.router->focus(a);
    r.feed(key(4, Phase::Down));
    r.router->focus(b);
    r.w->dispatch();
    r.feed(key(4, Phase::Up));
    REQUIRE(r.raw.size() == 2);
    CHECK(r.raw[0].first == a);
    CHECK(r.raw[1].first == a);
    CHECK(r.raw[1].second.phase == Phase::Up);
}

TEST_CASE("routing: same-category keys from distinct source parts release independently") {
    Rig r;
    Id a = r.box(0, 0, 10, 10);
    Id b = r.box(20, 0, 10, 10);
    r.bind(Source::Keyboard, InputBindingTarget::Focus);
    r.settle();
    Id second_keyboard = source_id(Source::Keyboard, 1);
    REQUIRE(r.w->create_with_id(second_keyboard, r.device));
    REQUIRE(r.w->add<InputSource>(second_keyboard));
    REQUIRE(r.w->set(second_keyboard, InputCategory{Source::Keyboard}));
    r.bind(second_keyboard, InputBindingTarget::Focus);
    r.router->focus(a);
    Input first = key(4, Phase::Down);
    Input second = first;
    second.source = second_keyboard;
    r.feed(first);
    r.feed(second);
    REQUIRE(r.raw.size() == 2);
    r.router->focus(b);
    r.w->dispatch();
    REQUIRE(r.raw.size() == 4);
    CHECK(r.raw[2].first == a);
    CHECK(r.raw[2].second.phase == Phase::Up);
    CHECK(r.raw[2].second.source == first.source);
    CHECK(r.raw[3].first == a);
    CHECK(r.raw[3].second.phase == Phase::Up);
    CHECK(r.raw[3].second.source == second_keyboard);
}

TEST_CASE("review P4: once a long press wins, its element's raw stream ends in a cancel, not an Up") {
    for (bool move : {false, true}) {
        Library r;
        Id e = r.box(0, 0, 100, 100);
        r.raw_input(e);
        Gestures g;
        g.kinds = gesture_bit(GestureKind::Tap) | gesture_bit(GestureKind::LongPress);
        r.w->set(e, g);
        r.settle();
        r.feed(pointer(1, Phase::Down, 50, 50));
        r.router->tick(600'000'000);
        r.w->dispatch();
        if (move) r.feed(pointer(1, Phase::Move, 51, 50));
        r.feed(pointer(1, Phase::Up, 51, 50));
        std::vector<Phase> raw = r.raw_phases(e);
        CHECK(raw == std::vector<Phase>{Phase::Down, Phase::Cancel});
        CHECK(std::any_of(r.gestures.begin(), r.gestures.end(), [](auto& x) { return x.second.kind == GestureKind::LongPress; }));
    }
}

TEST_CASE("review P5: a rotation that crosses 180 degrees turns by the angle swept, within its limits") {
    Library r;
    Id p = r.box(300, 300, 10, 10);
    Id h = r.box(-100, -25, 10, 50, p);
    Rotatable rot;
    rot.min_angle = -1;
    rot.max_angle = 1;
    r.w->set(h, rot);
    r.settle();
    r.feed(pointer(1, Phase::Down, 205, 320));
    r.feed(pointer(1, Phase::Move, 205, 280));
    float got = angle_of(r.w->get<Placement>(p)->rot);
    float turned = float(std::atan2(-20.0, -95.0) - std::atan2(20.0, -95.0) + 2 * M_PI);
    CHECK(got == doctest::Approx(turned).epsilon(0.01));
}

TEST_CASE("review P6: a predicted sample alone never escapes") {
    Library r;
    r.feed(pointer(1, Phase::Down, 5, 50));
    Input pred = pointer(1, Phase::Move, 150, 50);
    pred.flags = kPredicted;
    r.feed(pred);
    CHECK_FALSE(escaped(r));
}

TEST_CASE("review P7: a refused drag gives its hold back") {
    Rig r;
    CountingHolds holds(*r.w);
    install(*r.router, holds);
    Id e = r.w->create(r.root);
    Placement pl;
    pl.pos = {100, 0, 0};
    r.w->set(e, pl);
    r.w->set(e, Bounds{{0, 0, 0}, {100, 100, 0}});
    r.w->set(e, Draggable{});
    Authority a;
    a.device = kOther;
    r.w->set(e, a);
    r.settle();
    r.feed(pointer(1, Phase::Down, 150, 50));
    r.feed(pointer(1, Phase::Move, 190, 50));
    r.feed(pointer(1, Phase::Up, 190, 50));
    r.router->tick(0);
    CHECK(holds.open.empty());
}

TEST_CASE("review P8: decoding refuses NaN and keeps 64-bit pointer ids") {
    Writer w;
    w.var(1);
    w.var((1u << 5) | (1u << 12));
    for (int i = 0; i < 4; ++i) w.u8(0);
    w.put(std::nan(""));
    w.put(1.0);
    w.var((uint64_t(1) << 32) + 5);
    Reader rd(w.buf());
    std::vector<Input> out;
    CHECK_FALSE(decode(rd, out));
    CHECK(out.empty());
}

TEST_CASE("review P9: an element whose Placement or last shape is removed is no longer hit") {
    Rig r;
    Id e = r.box(0, 0, 10, 10);
    r.settle();
    REQUIRE(r.hit(5, 5).size() == 1);
    r.w->remove<Placement>(e);
    r.settle();
    CHECK(r.hit(5, 5).empty());
    CHECK_FALSE(r.w->has<WorldPlacement>(e));

    std::vector<ink::Sample> line;
    for (int i = 0; i <= 20; ++i) line.push_back({float(i * 4), 0, 0.5f, float(i)});
    Placement at;
    at.pos = {500, 50, 0};
    Id stroke = ink::create(*r.w, line, ink::Brush{}, {}, at, r.root);
    r.settle();
    r.settle();
    REQUIRE(r.hit(540, 50) == std::vector<Id>{stroke});
    r.w->remove<ink::Stroke>(stroke);
    r.settle();
    r.settle();
    CHECK(r.hit(540, 50).empty());
}

TEST_CASE("review P10: gesture handling applies on the hit path and never sideways") {
    for (bool overlay : {false, true}) {
        Library r;
        Id game = r.box(100, 0, 100, 100);
        r.handles(game, gesture_bit(GestureKind::Navigate));
        Id cover;
        if (overlay) cover = r.box(100, 0, 100, 100, {}, 1);
        r.settle();
        Vec3d before = r.w->get<ViewState>(r.viewer)->camera;
        r.feed(pointer(1, Phase::Down, 150, 50));
        CHECK(r.router->targets(1) == std::vector<Id>{overlay ? cover : game});
        r.feed(pointer(1, Phase::Move, 190, 50));
        Vec3d after = r.w->get<ViewState>(r.viewer)->camera;
        if (overlay) CHECK(before.x != after.x);
        else CHECK(before.x == after.x);
    }
}

TEST_CASE("review P15 and P16: reparenting moves an element's hit box, and deleting a parent removes its children") {
    Rig r;
    Id far = r.box(1000, 0, 10, 10);
    Id e = r.box(0, 0, 10, 10);
    r.settle();
    r.w->set_parent(r.w->handle(e), r.w->handle(far));
    r.settle();
    CHECK(r.hit(5, 5).empty());
    CHECK(r.hit(1005, 5).size() == 1);
    Id p = r.box(0, 100, 10, 10);
    r.box(0, 0, 10, 10, p);
    r.settle();
    r.w->destroy(p);
    r.settle();
    r.settle();
    CHECK(r.hit(5, 105).empty());
}

TEST_CASE("review M12: a settled pen value reaches ink code with the stroke and its sample, even after the lift") {
    std::vector<std::pair<Id, uint32_t>> settled;
    ink_input::Settings s;
    s.settle = [&](World&, Id stroke, uint32_t sample, const Input& in) {
        settled.push_back({stroke, sample});
        CHECK(in.pressure == doctest::Approx(0.9f));
    };
    Library r(s);
    Input down = pointer(1, Phase::Down, 300, 300, Source::Pencil);
    r.feed(down);
    Input est = pointer(1, Phase::Move, 310, 300, Source::Pencil);
    est.flags = kEstimated;
    est.of = 77;
    r.feed(est);
    r.feed(pointer(1, Phase::Up, 320, 300, Source::Pencil));
    Input settle;
    settle.kind = Kind::Settle;
    settle.source = source_id(Source::Pencil);
    settle.pointer = 1;
    settle.of = 77;
    settle.pressure = 0.9f;
    r.feed(settle);
    REQUIRE(settled.size() == 1);
    CHECK(settled[0].second == 1);
    CHECK(r.w->has<ink::Stroke>(settled[0].first));
}

TEST_CASE("ink: a settled pen value updates its sample while the sample waits unsealed, and the finished stroke keeps it; sealed ink stays final") {
    Library r;
    r.feed(pointer(1, Phase::Down, 300, 300, Source::Pencil));
    Input est = pointer(1, Phase::Move, 310, 300, Source::Pencil);
    est.flags = kEstimated;
    est.of = 78;
    est.pressure = 0.2f;
    r.feed(est);
    Id stroke;
    r.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) { stroke = id; });
    REQUIRE(stroke);
    Input settle;
    settle.kind = Kind::Settle;
    settle.source = source_id(Source::Pencil);
    settle.pointer = 1;
    settle.of = 78;
    settle.pressure = 0.9f;
    r.feed(settle);
    std::vector<ink::Sample> got = ink::samples(*r.w, stroke);
    REQUIRE(got.size() == 2);
    CHECK(got[1].pressure == doctest::Approx(0.9f).epsilon(0.01));
    r.settle();
    r.feed(pointer(1, Phase::Up, 320, 300, Source::Pencil));
    r.settle();
    r.settle();
    REQUIRE(r.w->get<ink::Stroke>(stroke)->complete == 1);
    got = ink::samples(*r.w, stroke);
    REQUIRE(got.size() >= 2);
    CHECK(got[1].pressure == doctest::Approx(0.9f).epsilon(0.01));
    CHECK(!ink::settle_sample(*r.w, stroke, 1, 0.1f, 0, 0, 0));
}

TEST_CASE("review L20: the escape gesture can be replaced but never removed") {
    Library r;
    r.router->reserve_escape({});
    swipe_escape(r, 1);
    CHECK(escaped(r));
}

TEST_CASE("node resolver refuses an unresolved hit without a source category") {
    Rig r;
    Id target = r.box(0, 0, 10, 10);
    r.raw_input(target);
    Id source = source_id(Source::Pencil, 1);
    REQUIRE(r.w->create_with_id(source, r.device));
    REQUIRE(r.w->add<InputSource>(source));
    r.bind(source, InputBindingTarget::UnderPointer);
    NodeResolver node(r.lib.picking());
    Input in = pointer(1, Phase::Down, 5, 5, Source::Pencil);
    in.source = source;
    in.target = target;
    in.flags = kResolve;
    CHECK_FALSE(node.resolve(*r.w, in));
}

TEST_CASE("review L16: the node bubbles past unchangeable elements and forgets captures on disconnect") {
    Rig r;
    Id game = r.box(0, 0, 100, 100);
    r.raw_input(game);
    r.settle();
    NodeResolver node(r.lib.picking());
    Input down = pointer(1, Phase::Down, 50, 50);
    down.flags = kResolve;
    down.step = r.shown();
    node.may_change = [&](World&, Id e) { return e != game; };
    REQUIRE(node.resolve(*r.w, down));
    CHECK(down.target == r.root);
    Input targeted = pointer(2, Phase::Move, 50, 50);
    targeted.target = game;
    CHECK_FALSE(node.resolve(*r.w, targeted));
    node.may_change = {};
    Input second = pointer(3, Phase::Down, 50, 50);
    second.flags = kResolve;
    second.step = r.shown();
    REQUIRE(node.resolve(*r.w, second));
    CHECK(second.target == game);
    node.disconnected();
    Input move = pointer(3, Phase::Move, 500, 500);
    move.flags = kResolve;
    move.step = r.shown();
    REQUIRE(node.resolve(*r.w, move));
    CHECK(move.target == r.root);
}

TEST_CASE("review L17: a sink context on an element this iPad may not change, or not shown to it, swallows nothing") {
    Rig r;
    Id panel = r.box(0, 0, 10, 10);
    r.bind(Source::Keyboard, InputBindingTarget::Focus);
    Binding b;
    b.action = 1;
    b.code = 4;
    ActionContext c;
    c.bindings = r.w->payloads().put(&b, sizeof(b), r.w->step_number());
    Id locked = r.box(50, 0, 10, 10);
    r.w->set(locked, c);
    r.settle();
    r.router->focus(panel);
    r.router->may_change = [&](World&, Id e) { return e != locked; };
    r.feed(key(4, Phase::Down));
    CHECK(r.actions.empty());
    REQUIRE(r.raw.size() == 1);
    CHECK(r.raw[0].first == panel);
    r.feed(key(4, Phase::Up));

    r.router->may_change = {};
    std::vector<Id> others{Id(kOther, 1)};
    set_audience(*r.w, locked, AudienceMode::Only, others);
    r.settle();
    r.raw.clear();
    r.feed(key(4, Phase::Down));
    CHECK(r.actions.empty());
    CHECK(r.raw.size() == 1);
}

TEST_CASE("review L19: a Pencil double-tap without a position goes to focus, not a stale hover") {
    Rig r;
    Id hovered = r.box(0, 0, 100, 100);
    Id panel = r.box(200, 0, 10, 10);
    r.settle();
    CHECK(r.hit(50, 50) == std::vector<Id>{hovered});
    r.feed(pointer(1, Phase::Hover, 50, 50, Source::Pencil));
    r.router->focus(panel);
    r.raw.clear();
    Input tap;
    tap.kind = Kind::PencilTap;
    tap.source = source_id(Source::Pencil);
    r.feed(tap);
    REQUIRE(r.raw.size() == 1);
    CHECK(r.raw[0].first == panel);
}

TEST_CASE("review L21: an object eraser does not delete a parent whose child this iPad may not change") {
    Library r;
    Id parent = r.box(100, 100, 50, 50);
    r.w->set(parent, Erasable{});
    Id child = r.box(0, 0, 10, 10, parent);
    Id tool = r.w->create();
    r.w->set(tool, ObjectEraser{});
    r.w->set(r.viewer, ActiveTool{tool});
    r.settle();
    r.router->may_change = [&](World&, Id e) { return e != child; };
    r.feed(pointer(1, Phase::Down, 130, 130, Source::Pencil));
    r.feed(pointer(1, Phase::Up, 130, 130, Source::Pencil));
    CHECK(r.w->alive(parent));
    CHECK(r.w->alive(child));
}

TEST_CASE("review L23: an escape's cancel carries the pointer's last position") {
    Rig r;
    Id e = r.box(100, 0, 100, 100);
    r.raw_input(e);
    r.settle();
    r.router->reserve_escape([](Router&, Handle) {
        struct Now : Recognizer {
            GestureKind kind() const override { return GestureKind::Escape; }
            bool admit(const Input&) override { return true; }
            void event(const Input& in) override {
                if (in.kind == Kind::Pointer && in.phase == Phase::Move && in.pointer == 9) router->escape();
            }
        };
        return std::unique_ptr<Recognizer>(std::make_unique<Now>());
    });
    r.feed(pointer(1, Phase::Down, 150, 50));
    r.feed(pointer(1, Phase::Move, 160, 55));
    Input settle;
    settle.kind = Kind::Settle;
    settle.source = source_id(Source::Finger);
    settle.pointer = 1;
    r.feed(settle);
    r.feed(pointer(9, Phase::Down, 400, 400));
    r.feed(pointer(9, Phase::Move, 410, 400));
    REQUIRE(!r.raw.empty());
    auto cancel = std::find_if(r.raw.begin(), r.raw.end(), [&](auto& x) { return x.first == e && x.second.phase == Phase::Cancel; });
    REQUIRE(cancel != r.raw.end());
    CHECK(cancel->second.at.x == 160);
}

TEST_CASE("review generality: a tool kind other than ink keeps the Pencil from drawing") {
    Library r;
    Id tool = r.w->create();
    r.w->set(tool, Erasable{});
    r.w->set(r.viewer, ActiveTool{tool});
    r.settle();
    size_t before = kids(r);
    r.feed(pointer(1, Phase::Down, 300, 300, Source::Pencil));
    r.feed(pointer(1, Phase::Up, 310, 300, Source::Pencil));
    CHECK(kids(r) == before);
    ink_input::InkTool pen;
    r.w->set(tool, pen);
    r.settle();
    r.feed(pointer(2, Phase::Down, 300, 300, Source::Pencil));
    CHECK(kids(r) == before + 1);
}

namespace {

// A board where this iPad may change only what it owns, with another iPad's element on it.
struct Shared : Library {
    std::vector<std::pair<Id, Interaction>> phases;
    Shared() {
        router->may_change = [](World& w, Id e) { return w.owns(e); };
        w->on<Interaction>([this](World&, Id id, const Interaction& e) { phases.push_back({id, e}); });
    }
    Id theirs(double x, double y, int32_t layer = 0) {
        Id e = box(x, y, 100, 100, {}, layer);
        w->set(e, Draggable{});
        Authority a;
        a.device = kOther;
        w->set(e, a);
        return e;
    }
};

// What a listener heard, kept by the test because the router retires the listener itself once its pointer ends.
struct Heard {
    bool lost = false;
    size_t after_lost = 0;
};

// Records what it hears, and whether anything came after it lost.
struct Listener : Recognizer {
    bool accept_on_down = false;
    Heard* heard = nullptr;
    GestureKind kind() const override { return GestureKind::Custom; }
    bool admit(const Input&) override { return true; }
    void event(const Input& in) override {
        if (heard && heard->lost) ++heard->after_lost;
        if (accept_on_down && in.phase == Phase::Down) accept(in.pointer);
    }
    void lost(PointerId) override {
        if (heard) heard->lost = true;
    }
};

} // namespace

TEST_CASE("access: the Pencil bubbles past another iPad's stroke and starts new ink on the board") {
    Shared r;
    std::vector<ink::Sample> samples{{0, 0, 0.5f, 0}, {100, 100, 0.5f, 1}};
    Placement at;
    at.pos = {300, 300, 0};
    Id other = ink::create(*r.w, samples, ink::Brush{}, ink::Pen{}, at, r.root);
    REQUIRE(other);
    Authority owner;
    owner.device = kOther;
    r.w->set(other, owner);
    r.settle();
    Placement before = *r.w->get<Placement>(other);
    size_t strokes = r.w->query<const ink::Stroke>().count();
    r.feed(pointer(1, Phase::Down, 350, 350, Source::Pencil));
    r.feed(pointer(1, Phase::Move, 380, 360, Source::Pencil));
    r.feed(pointer(1, Phase::Up, 390, 370, Source::Pencil));
    CHECK(r.w->query<const ink::Stroke>().count() == strokes + 1);
    Id annotation;
    r.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) {
        if (id != other && r.w->parent(id) == r.root) annotation = id;
    });
    REQUIRE(annotation);
    CHECK(r.w->parent(annotation) == r.root);
    CHECK(std::memcmp(r.w->get<Placement>(other), &before, sizeof(before)) == 0);
}

TEST_CASE("access: dragging another iPad's element raises refused, moves nothing, and the board pans instead") {
    Shared r;
    Id other = r.theirs(300, 300);
    r.settle();
    Vec3d camera = r.w->get<ViewState>(r.viewer)->camera;
    r.feed(pointer(1, Phase::Down, 350, 350));
    r.feed(pointer(1, Phase::Move, 420, 350));
    r.feed(pointer(1, Phase::Move, 440, 350));
    r.feed(pointer(1, Phase::Up, 440, 350));
    CHECK(r.w->get<Placement>(other)->pos.x == 300);
    CHECK(r.phases.empty());
    CHECK(r.w->get<ViewState>(r.viewer)->camera.x != camera.x);
}

TEST_CASE("access: an unchangeable top element bubbles to the board, never sideways to a sibling") {
    Shared r;
    Id below = r.box(300, 300, 100, 100);
    r.w->set(below, Draggable{});
    Id other = r.theirs(300, 300, 1);
    r.settle();
    Vec3d camera = r.w->get<ViewState>(r.viewer)->camera;
    Placement before = *r.w->get<Placement>(other);
    r.feed(pointer(1, Phase::Down, 350, 350));
    r.feed(pointer(1, Phase::Move, 420, 350));
    r.feed(pointer(1, Phase::Up, 440, 350));
    CHECK(r.w->get<Placement>(below)->pos.x == 300);
    CHECK(std::memcmp(r.w->get<Placement>(other), &before, sizeof(before)) == 0);
    CHECK(r.w->get<ViewState>(r.viewer)->camera.x != camera.x);
}

TEST_CASE("holds: a second hold on a component another hold of this iPad writes is refused") {
    Shared r;
    Id target = r.box(300, 300, 100, 100);
    r.w->set(target, Draggable{});
    Id handle = r.box(100, 100, 10, 10, target);
    r.w->set(handle, Resizable{});
    r.settle();
    r.feed(pointer(1, Phase::Down, 350, 350));
    r.feed(pointer(1, Phase::Move, 400, 350));
    REQUIRE(r.w->get<Placement>(target)->pos.x == doctest::Approx(350));
    r.settle();
    r.feed(pointer(2, Phase::Down, 455, 405));
    r.feed(pointer(2, Phase::Move, 520, 470));
    r.feed(pointer(1, Phase::Move, 420, 350));
    CHECK(r.w->get<Placement>(target)->scale.x == 1);
    CHECK(r.w->get<Placement>(target)->pos.x == doctest::Approx(370));
    bool refused = false;
    for (auto& [id, e] : r.phases) refused = refused || (id == target && e.kind == GestureKind::Resize && e.stage == Stage::Refused);
    CHECK(refused);
}

TEST_CASE("arena: a recognizer that lost hears nothing more of that pointer") {
    Rig r;
    Id e = r.box(300, 300, 100, 100);
    r.w->add<rv::TagA>(e);
    r.settle();
    Heard loser;
    r.router->recognize("loser", [](World& w) { return w.type<rv::TagA>(); }, [&](Router&, Handle) {
        auto l = std::make_unique<Listener>();
        l->heard = &loser;
        return std::unique_ptr<Recognizer>(std::move(l));
    });
    r.router->recognize("winner", [](World& w) { return w.type<Root>(); }, [](Router&, Handle) {
        auto l = std::make_unique<Listener>();
        l->accept_on_down = true;
        return std::unique_ptr<Recognizer>(std::move(l));
    });
    r.feed(pointer(1, Phase::Down, 350, 350));
    CHECK(loser.lost);
    r.feed(pointer(1, Phase::Move, 360, 350));
    r.feed(pointer(1, Phase::Up, 360, 350));
    CHECK(loser.after_lost == 0);
}

TEST_CASE("navigation: losing a second finger to an element keeps panning with the first") {
    Library r;
    Id button = r.box(500, 300, 100, 100);
    r.w->add<rv::TagA>(button);
    r.settle();
    r.router->recognize("button", [](World& w) { return w.type<rv::TagA>(); }, [](Router&, Handle) {
        auto l = std::make_unique<Listener>();
        l->accept_on_down = true;
        return std::unique_ptr<Recognizer>(std::move(l));
    });
    Input one = pointer(1, Phase::Down, 300, 300);
    r.feed(one);
    one.phase = Phase::Move;
    one.screen.x = 360;
    r.feed(one);
    double panned = r.w->get<ViewState>(r.viewer)->camera.x;
    r.feed(pointer(2, Phase::Down, 550, 350));
    one.screen.x = 420;
    r.feed(one);
    CHECK(r.w->get<ViewState>(r.viewer)->camera.x < panned);
}
