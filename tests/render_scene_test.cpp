#include <doctest/doctest.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

namespace {

constexpr int kLineSamples = 40;
constexpr float kSampleMs = 8;

std::vector<char> inter() {
    std::ifstream f(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::vector<ink::Sample> line(Vec2 a, Vec2 b) {
    std::vector<ink::Sample> out;
    for (int i = 0; i <= kLineSamples; ++i) {
        float t = float(i) / kLineSamples;
        ink::Sample s;
        s.x = a.x + (b.x - a.x) * t;
        s.y = a.y + (b.y - a.y) * t;
        s.t = float(i) * kSampleMs;
        out.push_back(s);
    }
    return out;
}

ink::Brush red_brush() {
    ink::Brush b;
    b.thinning = 0;
    b.color = {1, 0, 0, 1};
    return b;
}

// A board with a library, and a scene with the library's kinds.
struct Fixture {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    std::unique_ptr<GpuScene> scene;
    Hash128 font;
    Fixture() {
        lib.open();
        std::vector<char> bytes = inter();
        font = text::add_font(*w, bytes.data(), bytes.size());
    }
    GpuScene& start() {
        w->step();
        scene = std::make_unique<GpuScene>(*w, lib.order());
        add_ready_made_makers(*scene);
        scene->update(~0u);
        return *scene;
    }
    Id stroke(float y) { return ink::create(*w, line({0, y}, {40, y}), red_brush()); }
    Id image(uint32_t width, uint32_t height) {
        Id id = w->create(Id{});
        w->set(id, Placement{});
        w->set(id, image::Image{Hash128{3, 4}, width, height, 4, 0});
        return id;
    }
    Id described() {
        Id id = w->create(Id{});
        w->set(id, Placement{});
        w->set(id, RenderDescription{Hash128{5, 6}});
        return id;
    }
};

Id element_of(const GpuScene& s, uint32_t item) {
    const ElementData& e = s.elements()[s.items()[item].element];
    return Id(uint64_t(e.id[0]) | uint64_t(e.id[1]) << 32);
}

// The element whose item is at a draw-order position, from its record.
Id element_at(const GpuScene& s, size_t position) { return element_of(s, s.order()[position]); }

// The elements whose items were written since the last call.
std::vector<Id> items_written(GpuScene& s) {
    std::vector<Id> out;
    for (auto [first, end] : s.take_items_written())
        for (uint32_t i = first; i < end; ++i) out.push_back(element_of(s, i));
    return out;
}

// The elements whose records were written since the last call.
std::vector<Id> records_written(GpuScene& s) {
    std::vector<Id> out;
    for (auto [first, end] : s.take_elements_written())
        for (uint32_t slot = first; slot < end; ++slot) {
            const ElementData& e = s.elements()[slot];
            out.push_back(Id(uint64_t(e.id[0]) | uint64_t(e.id[1]) << 32));
        }
    return out;
}

} // namespace

TEST_CASE("render scene: strokes and text become items in draw order, each element's items together") {
    Fixture b;
    Id first = b.stroke(0);
    Id word = text::create(*b.w, "Hi", b.font);
    Id last = b.stroke(10);
    GpuScene& s = b.start();
    REQUIRE(s.size() == 3);
    REQUIRE(s.order().size() == 4);
    CHECK(element_at(s, 0) == first);
    CHECK(element_at(s, 1) == word);
    CHECK(element_at(s, 2) == word);
    CHECK(element_at(s, 3) == last);
    for (uint32_t i : s.order()) {
        const Item& item = s.items()[i];
        CHECK(item.kind == uint32_t(ItemKind::Outline));
        CHECK(item.rect.z > item.rect.x);
        CHECK(item.rect.w > item.rect.y);
    }
    const Item& stroke = s.items()[s.order()[0]];
    CHECK(stroke.color.x > 0.8f);
    CHECK(stroke.color.w == 1);
    CHECK_FALSE(s.atlas().texels().empty());
}

TEST_CASE("render scene: a layer above draws after, whatever the tree order") {
    Fixture b;
    Id raised = b.stroke(0);
    Placement p = *b.w->get<Placement>(raised);
    p.layer = 1;
    b.w->set(raised, p);
    Id plain = b.stroke(10);
    GpuScene& s = b.start();
    REQUIRE(s.order().size() == 2);
    CHECK(element_at(s, 0) == plain);
    CHECK(element_at(s, 1) == raised);
}

TEST_CASE("render scene: segments break around elements drawn by their own descriptions, and around each image") {
    Fixture b;
    Id first = b.stroke(0);
    b.stroke(5);
    Id between = b.described();
    Id after = b.stroke(10);
    Id picture = b.image(2, 2);
    Id last = b.stroke(15);
    GpuScene& s = b.start();
    REQUIRE(s.size() == 5);
    const WorldPlacement* at = b.w->get<WorldPlacement>(between);
    REQUIRE(at);
    DrawKey others[] = {draw_key(*at, between, b.lib.order())};
    std::vector<Segment> segs = s.segments(others);
    REQUIRE(segs.size() == 4);
    CHECK(segs[0].begin == 0);
    CHECK(segs[0].end == 2);
    CHECK(segs[0].first.id == first);
    CHECK(segs[1].begin == 2);
    CHECK(segs[1].end == 3);
    CHECK(segs[1].first.id == after);
    CHECK(segs[2].image == picture);
    CHECK(segs[2].end - segs[2].begin == 1);
    CHECK(s.items()[s.order()[segs[2].begin]].kind == uint32_t(ItemKind::Image));
    CHECK(segs[3].first.id == last);
    CHECK(segs[3].end == s.order().size());
    CHECK(s.segments({}).size() == 3);
}

TEST_CASE("render scene: moving an element rewrites only its record, in the step it moves; deleting it frees its items") {
    Fixture b;
    Id moved = b.stroke(0);
    Id word = text::create(*b.w, "Hi", b.font);
    GpuScene& s = b.start();
    items_written(s);
    records_written(s);
    Placement p = *b.w->get<Placement>(moved);
    p.pos.x += 5;
    b.w->set(moved, p);
    b.w->step();
    s.update(~0u);
    std::vector<Id> items = items_written(s), records = records_written(s);
    CHECK(std::find(items.begin(), items.end(), moved) == items.end());
    CHECK(std::find(records.begin(), records.end(), moved) != records.end());
    b.w->destroy(word);
    b.w->step();
    s.update(~0u);
    CHECK(s.size() == 1);
    CHECK(s.order().size() == 1);
    CHECK(element_at(s, 0) == moved);
}

TEST_CASE("render scene: elements another method draws are left out") {
    Fixture b;
    Id here = b.stroke(0);
    Id streamed = b.stroke(10);
    b.w->set(streamed, RenderOn{RenderMethod::NodeEncode});
    GpuScene& s = b.start();
    CHECK(s.size() == 2);
    s.update(1u << uint32_t(RenderMethod::IPadNative));
    REQUIRE(s.size() == 1);
    CHECK(element_at(s, 0) == here);
}

TEST_CASE("render scene: its description validates and queries the kinds with makers") {
    Fixture b;
    GpuScene& s = b.start();
    std::vector<std::string> kinds = s.kinds();
    CHECK(kinds == std::vector<std::string>{"dv::image::Image", "dv::ink::Stroke", "dv::text::Text"});
    Description d = scene_description(Hash128{1, 2}, Hash128{3, 4}, kinds);
    CHECK(validate(d).empty());
    CHECK(features(d) == (kFeatureCompute | kFeatureIndirect));
}
