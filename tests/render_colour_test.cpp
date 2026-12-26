#include <doctest/doctest.h>

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "davinci/render/colour.hpp"
#include "davinci/render/payload_view.hpp"

// Its own copy of the writer, private to this file.
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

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

namespace {

constexpr size_t kPngIhdrEnd = 8 + 4 + 4 + 13 + 4;

void put_be32(std::vector<std::byte>& out, uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) out.push_back(std::byte(v >> s));
}

// A PNG chunk; stb_image does not check chunk checksums, so the checksum is left zero.
std::vector<std::byte> chunk(const char* type, const std::vector<std::byte>& data) {
    std::vector<std::byte> out;
    put_be32(out, uint32_t(data.size()));
    for (int i = 0; i < 4; ++i) out.push_back(std::byte(type[i]));
    out.insert(out.end(), data.begin(), data.end());
    put_be32(out, 0);
    return out;
}

std::vector<std::byte> red_png(const std::vector<std::byte>& extra_chunk = {}) {
    const uint8_t red[4] = {255, 0, 0, 255};
    int len = 0;
    unsigned char* png = stbi_write_png_to_mem(red, 4, 1, 1, 4, &len);
    std::vector<std::byte> out(reinterpret_cast<std::byte*>(png), reinterpret_cast<std::byte*>(png) + len);
    STBIW_FREE(png);
    out.insert(out.begin() + kPngIhdrEnd, extra_chunk.begin(), extra_chunk.end());
    return out;
}

Vec4 first_pixel(const std::vector<std::byte>& encoded) {
    GpuData gpu;
    std::string error;
    REQUIRE_MESSAGE((*PayloadViews().find(kImageView))(encoded, gpu, error), error);
    uint16_t h[4];
    std::memcpy(h, gpu.bytes.data(), sizeof(h));
    return {from_half(h[0]), from_half(h[1]), from_half(h[2]), from_half(h[3])};
}

// An ICC profile holding only the three colorant tags, D50, as s15Fixed16 numbers.
std::vector<std::byte> icc_with(const double (&colorants)[3][3]) {
    constexpr uint32_t kHeader = 128, kTags = 3, kEntry = 12, kXyz = 20;
    std::vector<std::byte> out(kHeader);
    put_be32(out, kTags);
    const char* names[3] = {"rXYZ", "gXYZ", "bXYZ"};
    for (uint32_t t = 0; t < kTags; ++t) {
        for (int i = 0; i < 4; ++i) out.push_back(std::byte(names[t][i]));
        put_be32(out, kHeader + 4 + kTags * kEntry + t * kXyz);
        put_be32(out, kXyz);
    }
    for (const auto& c : colorants) {
        for (char ch : std::string("XYZ ")) out.push_back(std::byte(ch));
        put_be32(out, 0);
        for (double v : c) put_be32(out, uint32_t(int32_t(std::lround(v * 65536.0))));
    }
    return out;
}

std::vector<std::byte> iccp(const std::vector<std::byte>& icc) {
    int len = 0;
    unsigned char* z = stbi_zlib_compress(reinterpret_cast<unsigned char*>(const_cast<std::byte*>(icc.data())), int(icc.size()), &len, 8);
    std::vector<std::byte> data{std::byte('p'), std::byte('3'), std::byte(0), std::byte(0)};
    data.insert(data.end(), reinterpret_cast<std::byte*>(z), reinterpret_cast<std::byte*>(z) + len);
    STBIW_FREE(z);
    return chunk("iCCP", data);
}

constexpr double kP3Colorants[3][3] = {{0.515121, 0.241196, -0.001053}, {0.291977, 0.692245, 0.041885}, {0.157104, 0.066574, 0.784073}};
constexpr double kSrgbColorants[3][3] = {{0.436066, 0.222488, 0.013916}, {0.385147, 0.716873, 0.097076}, {0.143066, 0.060608, 0.714096}};

void check_colour(Vec4 got, Vec3 want) {
    INFO(got.x << " " << got.y << " " << got.z);
    CHECK(got.x == doctest::Approx(want.x).epsilon(2e-3));
    CHECK(std::abs(got.y - want.y) < 2e-3);
    CHECK(std::abs(got.z - want.z) < 2e-3);
}

} // namespace

TEST_CASE("render colour: the sRGB curve matches the exact power to float precision, from arithmetic alone") {
    const std::pair<float, double> exact[] = {{0.5f, 0.214041140482232551}, {0.75f, 0.522521553968392099}, {0.2f, 0.033104766570885055},
                                              {1.f, 1.0}, {0.04045f, 0.0031308049535603713}};
    for (auto [encoded, linear] : exact) {
        INFO(encoded);
        CHECK(std::abs(double(srgb_to_linear(encoded)) - linear) <= 2e-7 * linear);
    }
}

TEST_CASE("render colour: an image is read as Display P3 when a cICP chunk or an ICC profile says so, else as sRGB") {
    Vec3 srgb_red = conversion(kSrgb, kDisplayP3).apply({1, 0, 0});
    check_colour(first_pixel(red_png()), srgb_red);
    std::vector<std::byte> cicp_p3{std::byte(12), std::byte(13), std::byte(0), std::byte(1)};
    check_colour(first_pixel(red_png(chunk("cICP", cicp_p3))), {1, 0, 0});
    check_colour(first_pixel(red_png(iccp(icc_with(kP3Colorants)))), {1, 0, 0});
    check_colour(first_pixel(red_png(iccp(icc_with(kSrgbColorants)))), srgb_red);
}

TEST_CASE("render colour: an image larger than a texture is refused from its header, before it is decoded") {
    constexpr uint32_t kHuge = 20000;
    auto header_only = [](uint32_t width, uint32_t height) {
        std::vector<std::byte> png;
        for (char c : std::string("\x89PNG\r\n\x1a\n", 8)) png.push_back(std::byte(c));
        std::vector<std::byte> ihdr;
        put_be32(ihdr, width);
        put_be32(ihdr, height);
        for (uint8_t v : {8, 6, 0, 0, 0}) ihdr.push_back(std::byte(v));
        std::vector<std::byte> head = chunk("IHDR", ihdr), end = chunk("IEND", {});
        png.insert(png.end(), head.begin(), head.end());
        png.insert(png.end(), end.begin(), end.end());
        return png;
    };
    // The square one is past what stb_image decodes; the strip passes its header and is refused by the texture limit.
    for (std::pair<uint32_t, uint32_t> size : {std::pair{kHuge, kHuge}, std::pair{kHuge, 1u}}) {
        CAPTURE(size.first);
        CAPTURE(size.second);
        GpuData gpu;
        std::string error;
        CHECK_FALSE((*PayloadViews().find(kImageView))(header_only(size.first, size.second), gpu, error));
        CHECK(error == "the image is larger than a texture can be");
    }
}

TEST_CASE("render colour: the Display P3 primaries, given as extended sRGB below 0 and above 1, come out as themselves") {
    const std::pair<Vec4, Vec3> primaries[] = {{{1.093066f, -0.226742f, -0.150135f, 1}, {1, 0, 0}},
                                               {{-0.511605f, 1.018266f, -0.310675f, 1}, {0, 1, 0}},
                                               {{0, 0, 1.042022f, 1}, {0, 0, 1}}};
    for (const auto& [extended, primary] : primaries) {
        Vec4 got = working_colour(extended);
        INFO(got.x << " " << got.y << " " << got.z);
        CHECK(std::abs(got.x - primary.x) < 1e-4);
        CHECK(std::abs(got.y - primary.y) < 1e-4);
        CHECK(std::abs(got.z - primary.z) < 1e-4);
    }
}

TEST_CASE("render colour: a component's sRGB colour becomes premultiplied linear Display P3") {
    Vec4 black = working_colour({0, 0, 0, 1});
    CHECK(black.x == 0);
    CHECK(black.w == 1);
    Vec4 half_white = working_colour({1, 1, 1, 0.5f});
    CHECK(half_white.x == doctest::Approx(0.5f).epsilon(1e-4));
    CHECK(half_white.y == doctest::Approx(0.5f).epsilon(1e-4));
    CHECK(half_white.z == doctest::Approx(0.5f).epsilon(1e-4));
    Vec3 red = conversion(kSrgb, kDisplayP3).apply({1, 0, 0});
    Vec4 got = working_colour({1, 0, 0, 1});
    CHECK(got.x == doctest::Approx(red.x));
    CHECK(got.y == doctest::Approx(red.y));
    CHECK(got.z == doctest::Approx(red.z));
}
