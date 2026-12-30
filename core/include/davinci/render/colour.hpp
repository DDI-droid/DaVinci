#pragma once
#include <cstdint>
#include <span>
#include <vector>

#include "davinci/base.hpp"
#include "davinci/reflect.hpp"

// Colour into DaVinci's working space: linear light, Display P3 primaries, premultiplied alpha, half floats.
namespace dv::render {

struct Chromaticity {
    double x = 0, y = 0;
};

// A colour space's primaries and white point, as published chromaticities.
struct Primaries {
    Chromaticity red, green, blue, white;
};

constexpr Chromaticity kD65{0.3127, 0.3290};
constexpr Primaries kSrgb{{0.64, 0.33}, {0.30, 0.60}, {0.15, 0.06}, kD65};
constexpr Primaries kDisplayP3{{0.680, 0.320}, {0.265, 0.690}, {0.150, 0.060}, kD65};

struct Mat3 {
    double m[3][3] = {};
    Vec3 apply(Vec3 v) const;
};

// Converts linear RGB in one set of primaries to linear RGB in another with the same white point.
Mat3 conversion(const Primaries& from, const Primaries& to);

// The sRGB transfer function, which Display P3 shares: encoded to linear light, mirrored below 0, the same bits on every device.
float srgb_to_linear(float encoded);

uint16_t to_half(float f);
float from_half(uint16_t h);

// Straight-alpha 8-bit RGBA, sRGB-encoded in `primaries`, to premultiplied linear Display P3 in half floats.
std::vector<std::byte> srgb8_to_working(std::span<const uint8_t> rgba, uint32_t width, uint32_t halvings = 0, const Primaries& primaries = kSrgb);
// The same from 16 bits a channel.
std::vector<std::byte> srgb16_to_working(std::span<const uint16_t> rgba, uint32_t width, uint32_t halvings = 0, const Primaries& primaries = kSrgb);
// A component's colour in the working space, from straight-alpha sRGB as CSS gives it: 0 to 1, or extended past both for a colour outside sRGB.
Vec4 working_colour(Vec4 srgb);

} // namespace dv::render

DV_FIELDS(dv::render::Chromaticity, x, y)
DV_FIELDS(dv::render::Primaries, red, green, blue, white)
