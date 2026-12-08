#include <doctest/doctest.h>

#include <cmath>
#include <cstring>

#include "davinci/render/colour.hpp"

using namespace dv;
using namespace dv::render;

TEST_CASE("render colour: sRGB primaries convert to Display P3 as the published matrices give") {
    Mat3 m = conversion(kSrgb, kDisplayP3);
    Vec3 red = m.apply({1, 0, 0});
    CHECK(red.x == doctest::Approx(0.8225).epsilon(1e-3));
    CHECK(red.y == doctest::Approx(0.0332).epsilon(1e-2));
    CHECK(red.z == doctest::Approx(0.0171).epsilon(1e-2));
    Vec3 white = m.apply({1, 1, 1});
    CHECK(white.x == doctest::Approx(1).epsilon(1e-6));
    CHECK(white.y == doctest::Approx(1).epsilon(1e-6));
    CHECK(white.z == doctest::Approx(1).epsilon(1e-6));
    Vec3 same = conversion(kDisplayP3, kDisplayP3).apply({0.25f, 0.5f, 0.75f});
    CHECK(same.x == doctest::Approx(0.25));
    CHECK(same.y == doctest::Approx(0.5));
    CHECK(same.z == doctest::Approx(0.75));
}

TEST_CASE("render colour: the sRGB transfer function") {
    CHECK(srgb_to_linear(0) == 0);
    CHECK(srgb_to_linear(1) == doctest::Approx(1));
    CHECK(srgb_to_linear(0.5f) == doctest::Approx(0.21404).epsilon(1e-4));
    CHECK(srgb_to_linear(0.04f) == doctest::Approx(0.04 / 12.92));
}

TEST_CASE("render colour: half floats round to nearest even and keep infinities, NaN and subnormals") {
    for (float f : {0.f, 1.f, 0.5f, -2.f, 65504.f, std::ldexp(1.f, -24), std::ldexp(1.f, -14)}) CHECK(from_half(to_half(f)) == f);
    CHECK(from_half(to_half(1.f + std::ldexp(1.f, -11))) == 1.f);
    CHECK(from_half(to_half(1.f + 3 * std::ldexp(1.f, -11))) == 1.f + std::ldexp(1.f, -9));
    CHECK(std::isinf(from_half(to_half(1e6f))));
    CHECK(std::isinf(from_half(to_half(INFINITY))));
    CHECK(std::isnan(from_half(to_half(NAN))));
    CHECK(from_half(to_half(std::ldexp(1.f, -30))) == 0.f);
}

TEST_CASE("render colour: 8-bit sRGB pixels become premultiplied linear Display P3") {
    const uint8_t px[8] = {255, 255, 255, 128, 255, 0, 0, 255};
    std::vector<std::byte> out = srgb8_to_working(px);
    REQUIRE(out.size() == 2 * 4 * sizeof(uint16_t));
    uint16_t h[8];
    std::memcpy(h, out.data(), sizeof(h));
    float a = 128.f / 255.f;
    for (int c = 0; c < 4; ++c) CHECK(from_half(h[c]) == doctest::Approx(a).epsilon(1e-3));
    Vec3 red = conversion(kSrgb, kDisplayP3).apply({1, 0, 0});
    CHECK(from_half(h[4]) == doctest::Approx(red.x).epsilon(1e-3));
    CHECK(from_half(h[5]) == doctest::Approx(red.y).epsilon(1e-2));
    CHECK(from_half(h[7]) == 1.f);
}
