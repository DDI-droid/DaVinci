// An agent's drawing that says how big it is: its bounds come from that size, so touches find it.
#include <doctest/doctest.h>

#include "davinci/lib/media.hpp"
#include "davinci/render/description.hpp"
#include "input_rig.hpp"

using namespace dv;
using namespace dv::input;
using input_rig::pointer;

namespace {

constexpr Hash128 kDrawing{5, 6};

// The far corner of the entity's bounds, or nothing without any.
Vec2 corner(World& w, Id id) {
    const Bounds* b = w.get<Bounds>(id);
    return b ? Vec2{b->max.x, b->max.y} : Vec2{};
}

struct Board : input_rig::Rig {
    LocalHolds holds{*w};
    Board() { install(*router, holds); }
    Id drawing(double x, double y, Vec2 size) {
        const Id id = w->create(root);
        Placement p;
        p.pos = {x, y, 0};
        w->set(id, p);
        w->set(id, RenderDescription{kDrawing, size});
        settle();
        return id;
    }
    void check_size(Id id, float width, float height) {
        CHECK(corner(*w, id).x == width);
        CHECK(corner(*w, id).y == height);
    }
};

TEST_CASE("drawing: a tap inside a drawing's size is a tap on it, and one outside isn't") {
    Board b;
    const Id button = b.drawing(100, 50, {200, 80});
    Gestures asked;
    asked.kinds = gesture_bit(GestureKind::Tap);
    b.w->set(button, asked);
    b.settle();
    CHECK(b.hit(299, 129) == std::vector<Id>{button});
    CHECK(b.hit(301, 129).empty());
    CHECK(b.hit(99, 60).empty());
    b.feed(pointer(1, Phase::Down, 250, 100));
    b.feed(pointer(1, Phase::Up, 250, 100));
    b.feed(pointer(2, Phase::Down, 350, 100));
    b.feed(pointer(2, Phase::Up, 350, 100));
    REQUIRE(b.raised<Tap>().size() == 1);
    CHECK(b.raised<Tap>().front().first == button);
}

TEST_CASE("drawing: its bounds follow its size, and go with the size or the drawing") {
    Board b;
    const Id id = b.drawing(0, 0, {200, 80});
    b.check_size(id, 200, 80);
    b.w->set(id, RenderDescription{kDrawing, {300, 90}});
    b.settle();
    b.check_size(id, 300, 90);
    b.w->set(id, RenderDescription{kDrawing, {}});
    b.settle();
    CHECK(!b.w->has<Bounds>(id));
    b.w->set(id, RenderDescription{kDrawing, {200, 80}});
    b.settle();
    b.check_size(id, 200, 80);
    b.w->remove<RenderDescription>(id);
    b.settle();
    CHECK(!b.w->has<Bounds>(id));
}

TEST_CASE("drawing: without a size, the bounds that code set stay as they are") {
    Board b;
    const Id id = b.drawing(0, 0, {});
    CHECK(!b.w->has<Bounds>(id));
    b.w->set(id, Bounds{{0, 0, 0}, {10, 10, 0}});
    b.settle();
    b.w->set(id, RenderDescription{Hash128{7, 8}, {}});
    b.settle();
    b.check_size(id, 10, 10);
    b.w->remove<RenderDescription>(id);
    b.settle();
    b.check_size(id, 10, 10);
}

TEST_CASE("drawing: an image keeps its own bounds, and the drawing's size counts once the image is gone") {
    Board b;
    const Id id = b.drawing(0, 0, {200, 80});
    image::Image picture;
    picture.width = 40;
    picture.height = 30;
    b.w->set(id, picture);
    b.settle();
    b.check_size(id, 40, 30);
    b.w->set(id, RenderDescription{kDrawing, {300, 90}});
    b.settle();
    b.check_size(id, 40, 30);
    b.w->remove<image::Image>(id);
    b.settle();
    b.check_size(id, 300, 90);
}

} // namespace
