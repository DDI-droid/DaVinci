#include <doctest/doctest.h>

#include <cmath>
#include <vector>

#include "davinci/render/atlas.hpp"
#include "davinci/render/cover.hpp"

using namespace dv;
using namespace dv::render;

namespace {

constexpr int kRoundPoints = 64;
constexpr float kRadius = 100, kTwoPi = 6.2831853f;
constexpr int kDiagonalSteps = 40;
constexpr float kDiagonalLength = 1000, kDiagonalWidth = 10;
// hb-gpu's steps per unit in a blob's 16-bit coordinates.
constexpr int kHbUnits = 4;

std::vector<Vec2> round_shape() {
    std::vector<Vec2> out;
    for (int i = 0; i < kRoundPoints; ++i) {
        float a = kTwoPi * float(i) / kRoundPoints;
        out.push_back({kRadius * std::cos(a), kRadius * std::sin(a)});
    }
    return out;
}

// A thin band from the top left to the bottom right, with points all along both sides.
std::vector<Vec2> diagonal() {
    std::vector<Vec2> out;
    for (int i = 0; i <= kDiagonalSteps; ++i) {
        float t = kDiagonalLength * float(i) / kDiagonalSteps;
        out.push_back({t, t});
    }
    for (int i = kDiagonalSteps; i >= 0; --i) {
        float t = kDiagonalLength * float(i) / kDiagonalSteps;
        out.push_back({t + kDiagonalWidth, t});
    }
    return out;
}

std::span<const Texel> blob_texels(const Atlas& atlas, const Blob& b) { return atlas.texels().subspan(b.at, b.texels); }

CellClass cell(const Cover& c, uint32_t v, uint32_t h) { return c.cells[h * kMaxBands + v]; }

int count(const Cover& c, CellClass k) {
    int n = 0;
    for (uint32_t h = 0; h < c.hbands; ++h)
        for (uint32_t v = 0; v < c.vbands; ++v) n += cell(c, v, h) == k;
    return n;
}

} // namespace

TEST_CASE("render cover: a round shape's middle cells are inside, its corner cells outside, and cells by its edge need the curves") {
    Atlas atlas;
    std::vector<Vec2> points = round_shape();
    Lookup l = atlas.outline(Hash128{1, 1}, points);
    REQUIRE(l.found == Found::Ready);
    Cover c = cover_of(blob_texels(atlas, *l.blob));
    REQUIRE(c.hbands == kMaxBands);
    REQUIRE(c.vbands == kMaxBands);
    CHECK(cell(c, kMaxBands / 2, kMaxBands / 2) == CellClass::Inside);
    CHECK(cell(c, 0, 0) == CellClass::Outside);
    CHECK(cell(c, kMaxBands - 1, kMaxBands - 1) == CellClass::Outside);
    CHECK(cell(c, kMaxBands / 2, 0) == CellClass::Edge);
    CHECK(cell(c, 0, kMaxBands / 2) == CellClass::Edge);
    // Every band of a round shape reaches its whole width near the middle and less towards the top and bottom.
    CHECK(c.strips[kMaxBands / 2][1] - c.strips[kMaxBands / 2][0] > c.strips[0][1] - c.strips[0][0]);
}

TEST_CASE("render cover: a thin diagonal's bands keep only the x range near it, and no cell is inside") {
    Atlas atlas;
    std::vector<Vec2> points = diagonal();
    Lookup l = atlas.outline(Hash128{2, 2}, points);
    REQUIRE(l.found == Found::Ready);
    Cover c = cover_of(blob_texels(atlas, *l.blob));
    REQUIRE(c.hbands == kMaxBands);
    int width = l.blob->box.z - l.blob->box.x;
    for (uint32_t h = 0; h < c.hbands; ++h) {
        INFO("band " << h);
        CHECK(c.strips[h][0] <= c.strips[h][1]);
        // Three bands' share of a diagonal across the box, with room for the shape's width.
        CHECK((c.strips[h][1] - c.strips[h][0]) / kHbUnits < width * 5 / 16);
        if (h >= 2) CHECK(c.strips[h][0] > c.strips[h - 1][0]);
    }
    CHECK(count(c, CellClass::Inside) == 0);
    CHECK(count(c, CellClass::Outside) > count(c, CellClass::Edge));
}

TEST_CASE("render cover: the atlas keeps each blob's cover in the texels just before it, cells two bits each") {
    Atlas atlas;
    std::vector<Vec2> points = round_shape();
    Lookup l = atlas.outline(Hash128{3, 3}, points);
    REQUIRE(l.found == Found::Ready);
    REQUIRE(l.blob->at >= kCoverTexels);
    Cover c = cover_of(blob_texels(atlas, *l.blob));
    std::array<Texel, kCoverTexels> packed = pack(c);
    std::span<const Texel> stored = atlas.texels().subspan(l.blob->at - kCoverTexels, kCoverTexels);
    for (uint32_t i = 0; i < kCoverTexels; ++i)
        for (int k = 0; k < 4; ++k) CHECK(stored[i].v[k] == packed[i].v[k]);
    // Band 3's x range is the second pair of strip texel 1; cell (v 8, h 8) is bits 16..17 of cell texel 4.
    CHECK(stored[1].v[2] == c.strips[3][0]);
    CHECK(stored[1].v[3] == c.strips[3][1]);
    uint32_t bit = (8 * kMaxBands + 8) * kCellBits;
    uint16_t value = uint16_t(stored[kStripTexels + bit / kBitsPerTexel].v[(bit % kBitsPerTexel) / 16]);
    CHECK(CellClass((value >> (bit % 16)) & 3u) == CellClass::Inside);
}

TEST_CASE("render cover: a blob that is not what hb-gpu writes has no bands, so the scene draws its whole box") {
    std::vector<Texel> nonsense(3, Texel{{0, 99, 0, 0}});
    Cover c = cover_of(nonsense);
    CHECK(c.hbands == 0);
    CHECK(c.strips[0][0] > c.strips[0][1]);
}
