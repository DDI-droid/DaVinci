#include <doctest/doctest.h>

#include <hb.h>

#include <fstream>
#include <iterator>
#include <vector>

#include "davinci/payloads.hpp"
#include "davinci/render/atlas.hpp"
#include "davinci/render/cover.hpp"
#include "davinci/render/renderer.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

namespace {

std::vector<char> inter() {
    std::ifstream f(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

uint32_t glyph_of(const std::vector<char>& font, char c) {
    hb_blob_t* blob = hb_blob_create(font.data(), unsigned(font.size()), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    hb_face_t* face = hb_face_create(blob, 0);
    hb_font_t* f = hb_font_create(face);
    hb_codepoint_t g = 0;
    hb_font_get_nominal_glyph(f, hb_codepoint_t(c), &g);
    hb_font_destroy(f);
    hb_face_destroy(face);
    hb_blob_destroy(blob);
    return g;
}

constexpr float kRegular = 400, kBold = 700;

} // namespace

TEST_CASE("render atlas: a glyph is encoded once per font, weight and glyph, and the texels to send are its blob's, once") {
    auto w = test_world(0, size_t(1) << 30);
    std::vector<char> font = inter();
    REQUIRE(!font.empty());
    Hash128 h = w->payloads().put(font.data(), font.size(), w->step_number());
    Atlas atlas;
    uint32_t a = glyph_of(font, 'A');
    Lookup first = atlas.glyph(*w, h, kRegular, a);
    REQUIRE(first.found == Found::Ready);
    CHECK(first.blob->texels > 0);
    CHECK(first.blob->box.z > first.blob->box.x);
    CHECK(first.blob->box.w > first.blob->box.y);
    CHECK(first.blob->scale >= 1000);
    const std::vector<Written> written = atlas.take_written();
    REQUIRE(written.size() == 1);
    CHECK(written[0].at == first.blob->at - kCoverTexels);
    CHECK(written[0].texels.size() == kCoverTexels + first.blob->texels);
    CHECK(atlas.end() == first.blob->at + first.blob->texels);
    Lookup again = atlas.glyph(*w, h, kRegular, a);
    CHECK(again.blob == first.blob);
    CHECK(atlas.take_written().empty());
    Lookup bold = atlas.glyph(*w, h, kBold, a);
    REQUIRE(bold.found == Found::Ready);
    CHECK(bold.blob->at != first.blob->at);
    CHECK(atlas.glyph(*w, h, kRegular, glyph_of(font, ' ')).found == Found::Empty);
}

TEST_CASE("render atlas: a glyph of a font not here yet waits") {
    auto w = test_world(0, size_t(1) << 30);
    Atlas atlas;
    CHECK(atlas.glyph(*w, Hash128{7, 7}, kRegular, 36).found == Found::Waiting);
}

TEST_CASE("render atlas: an outline fills hb-gpu's coordinate range around its centre, whatever its size") {
    Atlas atlas;
    for (float side : {0.25f, 3.f, 40000.f}) {
        const Vec2 square[4] = {{10, 20}, {10 + side, 20}, {10 + side, 20 + side}, {10, 20 + side}};
        Lookup l = atlas.outline(Hash128{uint64_t(side * 4), 1}, square);
        INFO(side);
        REQUIRE(l.found == Found::Ready);
        CHECK(l.blob->origin.x == doctest::Approx(10 + side / 2));
        CHECK(l.blob->origin.y == doctest::Approx(20 + side / 2));
        float half = side / 2 * l.blob->scale;
        CHECK(half == doctest::Approx(8000).epsilon(1e-4));
        CHECK(l.blob->box.x == doctest::Approx(-half).epsilon(1e-3));
        CHECK(l.blob->box.z == doctest::Approx(half).epsilon(1e-3));
    }
    const Vec2 point[3] = {{1, 1}, {1, 1}, {1, 1}};
    CHECK(atlas.outline(Hash128{9, 9}, point).found == Found::Empty);
}

TEST_CASE("render atlas: a blob nothing holds is freed after a while and its texels are used again") {
    Atlas atlas;
    const Vec2 square[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    Lookup old = atlas.outline(Hash128{1, 1}, square);
    REQUIRE(old.found == Found::Ready);
    uint32_t at = old.blob->at, texels = old.blob->texels;
    atlas.hold(old.key);
    for (uint64_t r = 1; r <= kKeepRenderings + 2; ++r) atlas.sweep(r);
    CHECK(atlas.outline(Hash128{1, 1}, square).blob->at == at);
    atlas.release(old.key);
    uint64_t released = kKeepRenderings + 2;
    atlas.sweep(released);
    for (uint64_t r = released + 1; r <= released + kKeepRenderings + 1; ++r) atlas.sweep(r);
    const Vec2 other[4] = {{0, 0}, {2, 0}, {2, 2}, {0, 2}};
    Lookup next = atlas.outline(Hash128{2, 2}, other);
    REQUIRE(next.found == Found::Ready);
    CHECK(next.blob->texels == texels);
    CHECK(next.blob->at == at);
}

TEST_CASE("render atlas: a blob that draws nothing, as a space does, frees no texels when it goes") {
    Atlas atlas;
    const Vec2 point[3] = {{1, 1}, {1, 1}, {1, 1}}, square[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    REQUIRE(atlas.outline(Hash128{1, 1}, point).found == Found::Empty);
    atlas.sweep(kKeepRenderings + 1);
    CHECK(atlas.end() == 0);
    REQUIRE(atlas.outline(Hash128{2, 2}, square).found == Found::Ready);
    const std::vector<Written> written = atlas.take_written();
    REQUIRE(written.size() == 1);
    CHECK(written[0].at == 0);
}
