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

// All that a new atlas has to send.
std::vector<Texel> written(Atlas& atlas) {
    std::vector<Written> all = atlas.take_written();
    REQUIRE(all.size() == 1);
    REQUIRE(all[0].at == 0);
    return std::move(all[0].texels);
}

std::span<const Texel> blob_texels(std::span<const Texel> all, const Blob& b) { return all.subspan(b.at, b.texels); }

int width_of(const Cover& c, uint32_t band) { return (c.strips[band][1] - c.strips[band][0]) / kHbUnits; }

} // namespace

TEST_CASE("render cover: a round shape's bands reach its whole width in the middle and less towards the top") {
    Atlas atlas;
    std::vector<Vec2> points = round_shape();
    Lookup l = atlas.outline(Hash128{1, 1}, points);
    REQUIRE(l.found == Found::Ready);
    Cover c = cover_of(blob_texels(written(atlas), *l.blob));
    REQUIRE(c.hbands == kMaxBands);
    int width = int(l.blob->box.z - l.blob->box.x);
    CHECK(width_of(c, kMaxBands / 2) >= width - 2);
    CHECK(width_of(c, 0) < width_of(c, kMaxBands / 2));
    CHECK(width_of(c, kMaxBands - 1) < width_of(c, kMaxBands / 2));
}

TEST_CASE("render cover: a thin diagonal's bands keep only the x range near it") {
    Atlas atlas;
    std::vector<Vec2> points = diagonal();
    Lookup l = atlas.outline(Hash128{2, 2}, points);
    REQUIRE(l.found == Found::Ready);
    Cover c = cover_of(blob_texels(written(atlas), *l.blob));
    REQUIRE(c.hbands == kMaxBands);
    int width = int(l.blob->box.z - l.blob->box.x);
    for (uint32_t h = 0; h < c.hbands; ++h) {
        INFO("band " << h);
        CHECK(c.strips[h][0] <= c.strips[h][1]);
        // Three bands' share of a diagonal across the box, with room for the shape's width.
        CHECK(width_of(c, h) < width * 5 / 16);
        if (h >= 2) CHECK(c.strips[h][0] > c.strips[h - 1][0]);
    }
}

TEST_CASE("render cover: the atlas keeps each blob's cover in the texels just before it, two bands a texel") {
    Atlas atlas;
    std::vector<Vec2> points = round_shape();
    Lookup l = atlas.outline(Hash128{3, 3}, points);
    REQUIRE(l.found == Found::Ready);
    REQUIRE(l.blob->at >= kCoverTexels);
    const std::vector<Texel> all = written(atlas);
    Cover c = cover_of(blob_texels(all, *l.blob));
    std::array<Texel, kCoverTexels> packed = pack(c);
    std::span<const Texel> stored = std::span(all).subspan(l.blob->at - kCoverTexels, kCoverTexels);
    for (uint32_t i = 0; i < kCoverTexels; ++i)
        for (int k = 0; k < 4; ++k) CHECK(stored[i].v[k] == packed[i].v[k]);
    // Band 3's x range is the second pair of texel 1.
    CHECK(stored[1].v[2] == c.strips[3][0]);
    CHECK(stored[1].v[3] == c.strips[3][1]);
}

TEST_CASE("render cover: a blob that is not what hb-gpu writes has no bands, so the scene draws its whole box") {
    std::vector<Texel> nonsense(3, Texel{{0, 99, 0, 0}});
    Cover c = cover_of(nonsense);
    CHECK(c.hbands == 0);
    CHECK(c.strips[0][0] > c.strips[0][1]);
}
