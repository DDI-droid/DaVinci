// What the scene draws of an entity that a node draws: the node's picture, and what this device drew of it where there is none.
#include <doctest/doctest.h>

#include <cmath>

#include "davinci/lib/board.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "test_world.hpp"

namespace nodepicture {
// An entity's look, drawn by the test's own maker once it is here.
struct Look {
    float width = 0;
    uint8_t here = 1;
    uint8_t pad[3] = {};
};
} // namespace nodepicture

DV_FIELDS(nodepicture::Look, width, here, pad)

using namespace dv;
using namespace dv::render;
using nodepicture::Look;

namespace {

constexpr uint32_t kIpad = 1u << uint32_t(RenderMethod::IPadNative);
constexpr DeviceHandle kTexture = 7;

NodePicture picture(uint32_t number = 1, Quat turn = {}) {
    surface::Surface s;
    s.number = number;
    s.width = 20;
    s.height = 10;
    s.min = {-10, -5};
    s.max = {10, 5};
    s.turn = turn;
    return {kTexture, s};
}

struct OpenBoard {
    OpenBoard() { lib.open(); }
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
};

struct Fixture : OpenBoard {
    GpuScene scene{*w, lib.order()};

    Fixture() {
        scene.add_maker(Reflect<Look>::name, [](World& world, Id id, ItemBuilder& out) {
            const Look& look = *world.get<Look>(id);
            if (!look.here) return out.wait();
            out.items.push_back({{0, 0, look.width, 1}, {}, {1, 1, 1, 1}, uint32_t(ItemKind::Outline)});
        });
    }
    Id entity(float width) {
        const Id id = w->create(lib.root());
        w->set(id, Placement{});
        w->set(id, Look{width});
        return id;
    }
    void draw_on(Id id, RenderMethod method) { w->set(id, RenderOn{method}); }
    void step() {
        w->step();
        scene.update(kIpad);
    }
    // The items of one entity, in draw order.
    std::vector<Item> items(Id id) const {
        std::vector<Item> out;
        for (const Segment& s : scene.segments_of(id))
            for (uint32_t i = s.begin; i < s.end; ++i) out.push_back(scene.items()[scene.order()[i]]);
        return out;
    }
    bool drawn_here(Id id) const { return items(id).size() == 1 && items(id)[0].kind == uint32_t(ItemKind::Outline); }
    bool as_picture(Id id) const { return items(id).size() == 1 && items(id)[0].kind == uint32_t(ItemKind::Image); }
    ElementData record(Id id) const { return scene.elements()[items(id).at(0).element]; }
};

} // namespace

TEST_CASE("render node picture: it lies where the node drew it from, in the entity's place among the others") {
    Fixture f;
    const Id under = f.entity(1), drawn = f.entity(2), over = f.entity(3);
    f.draw_on(drawn, RenderMethod::NodeEncode);
    f.step();
    f.scene.show_picture(drawn, picture());
    f.step();
    REQUIRE(f.as_picture(drawn));
    const Item item = f.items(drawn)[0];
    CHECK(item.rect.x == -10);
    CHECK(item.rect.y == -5);
    CHECK(item.rect.z == 10);
    CHECK(item.rect.w == 5);
    CHECK(item.color.w == 1);
    const std::vector<Segment> segments = f.scene.segments({});
    REQUIRE(segments.size() == 3);
    CHECK(segments[0].first.id == under);
    CHECK(segments[1].image == drawn);
    CHECK(segments[2].first.id == over);
    REQUIRE(f.scene.picture(drawn));
    CHECK(f.scene.picture(drawn)->texture == kTexture);
}

TEST_CASE("render node picture: it moves and grows with the entity, and turns by what the entity turned since it was drawn") {
    Fixture f;
    const float half = std::sqrt(0.5f);
    const Quat quarter{0, 0, half, half};
    const Id id = f.entity(1);
    f.draw_on(id, RenderMethod::NodeEncode);
    Placement p;
    p.pos = {30, 40, 0};
    p.rot = quarter;
    p.scale = {2, 2, 1};
    f.w->set(id, p);
    f.step();
    f.scene.show_picture(id, picture(1, quarter));
    f.step();
    CHECK(f.record(id).rot.w == doctest::Approx(1));
    CHECK(f.record(id).rot.z == doctest::Approx(0));
    p.pos.x = 50;
    p.rot = {0, 0, 1, 0};
    f.w->set(id, p);
    f.step();
    const ElementData moved = f.record(id);
    CHECK(moved.pos_hi.x == 50);
    CHECK(moved.scale.x == 2);
    CHECK(moved.rot.z == doctest::Approx(half));
    CHECK(moved.rot.w == doctest::Approx(half));
}

TEST_CASE("render node picture: an entity that goes to a node keeps its look here until the node's first picture") {
    Fixture f;
    const Id id = f.entity(4);
    f.step();
    REQUIRE(f.drawn_here(id));
    f.draw_on(id, RenderMethod::NodeEncode);
    f.step();
    CHECK(f.drawn_here(id));
    f.step();
    CHECK(f.drawn_here(id));
    f.scene.show_picture(id, picture());
    f.step();
    CHECK(f.as_picture(id));
    f.scene.show_picture(id, picture(2));
    f.step();
    CHECK(f.as_picture(id));
}

TEST_CASE("render node picture: one that a node draws and this device never drew shows its look here until the first picture, and again once there is none") {
    Fixture f;
    const Id id = f.entity(4);
    f.draw_on(id, RenderMethod::NodeEncode);
    f.step();
    CHECK(f.drawn_here(id));
    f.scene.show_picture(id, picture());
    f.step();
    CHECK(f.as_picture(id));
    f.scene.drop_picture(id);
    f.step();
    CHECK(f.drawn_here(id));
}

TEST_CASE("render node picture: an entity on its way to a node keeps its look also when the scene starts after steps went by without it") {
    Fixture f;
    const Id id = f.entity(4);
    f.step();
    f.draw_on(id, RenderMethod::NodeEncode);
    f.step();
    REQUIRE(f.drawn_here(id));
    f.w->stop_system("dv.scene");
    f.w->step();
    REQUIRE(f.w->system("dv.scene"));
    f.step();
    CHECK(f.drawn_here(id));
}

TEST_CASE("render node picture: an entity that comes back keeps the node's picture until this device can draw it") {
    Fixture f;
    const Id id = f.entity(4);
    f.draw_on(id, RenderMethod::NodeEncode);
    f.w->set(id, Look{4, 0});
    f.step();
    f.scene.show_picture(id, picture());
    f.step();
    f.draw_on(id, RenderMethod::IPadNative);
    f.step();
    CHECK(f.as_picture(id));
    CHECK(f.scene.picture(id));
    f.step();
    CHECK(f.as_picture(id));
    f.w->set(id, Look{4, 1});
    f.step();
    CHECK(f.drawn_here(id));
    CHECK_FALSE(f.scene.picture(id));
}

TEST_CASE("render node picture: one that is let go stays until this device can draw the entity, and goes at once where there is nothing else to draw") {
    Fixture f;
    const Id id = f.entity(4), bare = f.w->create(f.lib.root());
    f.w->set(bare, Placement{});
    f.w->set(id, Look{4, 0});
    for (const Id drawn : {id, bare}) {
        f.draw_on(drawn, RenderMethod::NodeEncode);
        f.scene.show_picture(drawn, picture());
    }
    f.step();
    REQUIRE(f.as_picture(id));
    REQUIRE(f.as_picture(bare));
    for (const Id drawn : {id, bare}) f.scene.let_picture_go(drawn);
    f.step();
    CHECK(f.as_picture(id));
    CHECK(f.scene.picture(id));
    CHECK(f.items(bare).empty());
    CHECK_FALSE(f.scene.picture(bare));

    f.scene.show_picture(id, picture(2));
    f.w->set(id, Look{4, 1});
    f.step();
    CHECK(f.as_picture(id));
    f.scene.let_picture_go(id);
    f.step();
    CHECK(f.drawn_here(id));
    CHECK_FALSE(f.scene.picture(id));
}

TEST_CASE("render node picture: an entity that nothing draws, or that is deleted, shows nothing") {
    Fixture f;
    const Id hidden = f.entity(1), gone = f.entity(2);
    f.step();
    f.draw_on(hidden, RenderMethod::None);
    f.draw_on(gone, RenderMethod::NodeEncode);
    f.scene.show_picture(gone, picture());
    f.step();
    CHECK(f.items(hidden).empty());
    REQUIRE(f.as_picture(gone));
    f.scene.show_picture(hidden, picture());
    f.step();
    CHECK(f.items(hidden).empty());
    CHECK_FALSE(f.scene.picture(hidden));
    f.w->destroy(gone);
    f.step();
    CHECK(f.scene.size() == 0);
    CHECK_FALSE(f.scene.picture(gone));
}
