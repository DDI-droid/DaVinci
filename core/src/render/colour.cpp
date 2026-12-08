#include "davinci/render/colour.hpp"

#include <array>
#include <cmath>
#include <cstring>

namespace dv::render {

namespace {

constexpr float kSrgbBreak = 0.04045f;
constexpr float kSrgbLinearSlope = 12.92f;
constexpr float kSrgbOffset = 0.055f;
constexpr float kSrgbGamma = 2.4f;
constexpr float kByteMax = 255.f;

Mat3 multiply(const Mat3& a, const Mat3& b) {
    Mat3 out;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) out.m[i][j] += a.m[i][k] * b.m[k][j];
    return out;
}

Mat3 inverse(const Mat3& a) {
    const auto& m = a.m;
    double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                 m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    Mat3 out;
    out.m[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
    out.m[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
    out.m[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    out.m[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
    out.m[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
    out.m[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    out.m[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
    out.m[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
    out.m[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    return out;
}

std::array<double, 3> xyz(Chromaticity c) { return {c.x / c.y, 1.0, (1.0 - c.x - c.y) / c.y}; }

// Linear RGB to CIE XYZ: the primaries' XYZ as columns, scaled so that RGB (1, 1, 1) is the white point.
Mat3 to_xyz(const Primaries& p) {
    Mat3 cols;
    std::array<std::array<double, 3>, 3> prim = {xyz(p.red), xyz(p.green), xyz(p.blue)};
    for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 3; ++r) cols.m[r][c] = prim[size_t(c)][size_t(r)];
    std::array<double, 3> w = xyz(p.white);
    Mat3 inv = inverse(cols);
    for (int c = 0; c < 3; ++c) {
        double s = inv.m[c][0] * w[0] + inv.m[c][1] * w[1] + inv.m[c][2] * w[2];
        for (int r = 0; r < 3; ++r) cols.m[r][c] *= s;
    }
    return cols;
}

} // namespace

Vec3 Mat3::apply(Vec3 v) const {
    return {float(m[0][0] * v.x + m[0][1] * v.y + m[0][2] * v.z), float(m[1][0] * v.x + m[1][1] * v.y + m[1][2] * v.z),
            float(m[2][0] * v.x + m[2][1] * v.y + m[2][2] * v.z)};
}

Mat3 conversion(const Primaries& from, const Primaries& to) { return multiply(inverse(to_xyz(to)), to_xyz(from)); }

float srgb_to_linear(float e) {
    return e <= kSrgbBreak ? e / kSrgbLinearSlope : std::pow((e + kSrgbOffset) / (1.f + kSrgbOffset), kSrgbGamma);
}

// Round to nearest even, with subnormals, infinities and NaN kept.
uint16_t to_half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    uint32_t mant = x & 0x7FFFFFu;
    int32_t exp = int32_t((x >> 23) & 0xFF);
    if (exp == 0xFF) return uint16_t(sign | 0x7C00u | (mant ? 0x200u : 0));
    int32_t e = exp - 127 + 15;
    if (e >= 0x1F) return uint16_t(sign | 0x7C00u);
    if (e <= 0) {
        if (e < -10) return uint16_t(sign);
        mant |= 0x800000u;
        uint32_t shift = uint32_t(14 - e);
        uint32_t half = mant >> shift;
        uint32_t rest = mant & ((1u << shift) - 1), mid = 1u << (shift - 1);
        if (rest > mid || (rest == mid && (half & 1))) ++half;
        return uint16_t(sign | half);
    }
    uint32_t half = (uint32_t(e) << 10) | (mant >> 13);
    uint32_t rest = mant & 0x1FFFu;
    if (rest > 0x1000u || (rest == 0x1000u && (half & 1))) ++half;
    return uint16_t(sign | half);
}

float from_half(uint16_t h) {
    uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, mant = h & 0x3FF;
    float v = exp == 0 ? std::ldexp(float(mant), -24) : exp == 31 ? (mant ? NAN : INFINITY) : std::ldexp(float(mant | 0x400), int(exp) - 25);
    return sign ? -v : v;
}

std::vector<std::byte> srgb8_to_working(std::span<const uint8_t> rgba, const Primaries& primaries) {
    Mat3 to_p3 = conversion(primaries, kDisplayP3);
    std::array<float, 256> linear;
    for (int i = 0; i < 256; ++i) linear[size_t(i)] = srgb_to_linear(float(i) / kByteMax);
    std::vector<std::byte> out(rgba.size() / 4 * 4 * sizeof(uint16_t));
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        float a = float(rgba[i + 3]) / kByteMax;
        Vec3 c = to_p3.apply({linear[rgba[i]], linear[rgba[i + 1]], linear[rgba[i + 2]]});
        uint16_t px[4] = {to_half(c.x * a), to_half(c.y * a), to_half(c.z * a), to_half(a)};
        std::memcpy(out.data() + i * sizeof(uint16_t), px, sizeof(px));
    }
    return out;
}

} // namespace dv::render
