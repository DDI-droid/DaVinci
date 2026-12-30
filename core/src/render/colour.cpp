#include "davinci/render/colour.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace dv::render {

namespace {

constexpr float kSrgbBreak = 0.04045f;
constexpr float kSrgbLinearSlope = 12.92f;
constexpr float kSrgbOffset = 0.055f;
constexpr double kSrgbGamma = 2.4;
// Terms of the series below: enough that float results are exact to their last bit.
constexpr int kLogTerms = 8, kExpTerms = 14;
constexpr double kLn2 = 0.693147180559945309417232121458;
constexpr double kSqrtHalf = 0.707106781186547524400844362105;
// IEEE single and half float fields.
constexpr uint32_t kFloatMantissa = 0x7FFFFFu, kFloatImplicit = 0x800000u, kFloatExpMax = 0xFF;
constexpr int32_t kFloatBias = 127, kHalfBias = 15, kHalfSubnormalLimit = -10;
constexpr uint32_t kHalfSign = 0x8000u, kHalfInfinity = 0x7C00u, kHalfQuiet = 0x200u, kHalfExpMax = 0x1F, kHalfMantissa = 0x3FF,
                   kHalfImplicit = 0x400u;
// Mantissa bits a half drops from a single, and the halfway point of what is dropped.
constexpr uint32_t kDroppedBits = 0x1FFFu, kHalfway = 0x1000u;
constexpr int kDroppedShift = 13, kHalfMantissaBits = 10, kSubnormalShift = 14, kHalfMinExp = -24, kHalfNormalShift = 25;

// x^y for x > 0 from IEEE arithmetic alone, so every device gets the same bits, whatever its libm.
double power(double x, double y) {
    int e = 0;
    double m = std::frexp(x, &e);
    if (m < kSqrtHalf) {
        m *= 2;
        --e;
    }
    double s = (m - 1) / (m + 1), s2 = s * s, term = s, ln = 0;
    for (int k = 0; k < kLogTerms; ++k, term *= s2) ln += term / double(2 * k + 1);
    double t = y * (2 * ln + double(e) * kLn2);
    double n = std::floor(t / kLn2 + 0.5), f = t - n * kLn2, sum = 1, part = 1;
    for (int k = 1; k <= kExpTerms; ++k) {
        part *= f / double(k);
        sum += part;
    }
    return std::ldexp(sum, int(n));
}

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
    if (e < 0) return -srgb_to_linear(-e);
    if (e <= kSrgbBreak) return e / kSrgbLinearSlope;
    return float(power((double(e) + kSrgbOffset) / (1.0 + kSrgbOffset), kSrgbGamma));
}

// Round to nearest even, with subnormals, infinities and NaN kept.
uint16_t to_half(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & kHalfSign;
    uint32_t mant = x & kFloatMantissa;
    int32_t exp = int32_t((x >> 23) & kFloatExpMax);
    if (exp == int32_t(kFloatExpMax)) return uint16_t(sign | kHalfInfinity | (mant ? kHalfQuiet : 0));
    int32_t e = exp - kFloatBias + kHalfBias;
    if (e >= int32_t(kHalfExpMax)) return uint16_t(sign | kHalfInfinity);
    if (e <= 0) {
        if (e < kHalfSubnormalLimit) return uint16_t(sign);
        mant |= kFloatImplicit;
        uint32_t shift = uint32_t(kSubnormalShift - e);
        uint32_t half = mant >> shift;
        uint32_t rest = mant & ((1u << shift) - 1), mid = 1u << (shift - 1);
        if (rest > mid || (rest == mid && (half & 1))) ++half;
        return uint16_t(sign | half);
    }
    uint32_t half = (uint32_t(e) << kHalfMantissaBits) | (mant >> kDroppedShift);
    uint32_t rest = mant & kDroppedBits;
    if (rest > kHalfway || (rest == kHalfway && (half & 1))) ++half;
    return uint16_t(sign | half);
}

float from_half(uint16_t h) {
    uint32_t sign = (h >> 15) & 1, exp = (h >> kHalfMantissaBits) & kHalfExpMax, mant = h & kHalfMantissa;
    float v = exp == 0              ? std::ldexp(float(mant), kHalfMinExp)
              : exp == kHalfExpMax ? (mant ? NAN : INFINITY)
                                   : std::ldexp(float(mant | kHalfImplicit), int(exp) - kHalfNormalShift);
    return sign ? -v : v;
}

namespace {

// The premultiplied light in Display P3 and the opacity of each pixel that is left, from linear light; every pixel counts for one of those.
template <class T, class Linear, class Store>
std::vector<std::byte> to_working(std::span<const T> rgba, uint32_t width, uint32_t halvings, const Primaries& primaries, Linear&& linear, Store&& store) {
    constexpr float kMax = std::numeric_limits<T>::max();
    const Mat3 to_p3 = conversion(primaries, kDisplayP3);
    const uint32_t height = uint32_t(rgba.size() / 4 / width), columns = halved(width, halvings), rows = halved(height, halvings);
    std::vector<std::byte> out(size_t(columns) * rows * 4 * sizeof(T));
    std::byte* to = out.data();
    for (uint32_t row = 0; row < rows; ++row)
        for (uint32_t column = 0; column < columns; ++column, to += 4 * sizeof(T)) {
            const uint32_t top = row * height / rows, bottom = (row + 1) * height / rows;
            const uint32_t left = column * width / columns, right = (column + 1) * width / columns;
            float sum[4] = {};
            for (uint32_t y = top; y < bottom; ++y)
                for (const T *p = &rgba[(size_t(y) * width + left) * 4], *end = p + size_t(right - left) * 4; p != end; p += 4) {
                    const float opacity = float(p[3]) / kMax;
                    for (int c = 0; c < 3; ++c) sum[c] += linear(p[c]) * opacity;
                    sum[3] += opacity;
                }
            const float each = 1 / float((bottom - top) * (right - left));
            const std::array<T, 4> px = store(to_p3.apply({sum[0] * each, sum[1] * each, sum[2] * each}), sum[3] * each);
            std::memcpy(to, px.data(), sizeof(px));
        }
    return out;
}

} // namespace

Srgb::Srgb() {
    for (size_t i = 0; i < light.size(); ++i) light[i] = srgb_to_linear(float(i) / 255);
    for (int i = 0, code = 0; i <= kSteps; ++i) {
        while (code < 255 && srgb_to_linear((float(code) + 0.5f) / 255) < float(i) / kSteps) ++code;
        codes[size_t(i)] = uint8_t(code);
    }
}

const Srgb& srgb() {
    static const Srgb table;
    return table;
}

std::vector<std::byte> srgb8_to_working(std::span<const uint8_t> rgba, uint32_t width, uint32_t halvings, const Primaries& primaries) {
    const Srgb& table = srgb();
    return to_working(rgba, width, halvings, primaries, [&](uint8_t v) { return table.light[v]; }, [&](Vec3 c, float opacity) {
        return std::array<uint8_t, 4>{table.code(c.x), table.code(c.y), table.code(c.z), uint8_t(opacity * 255 + 0.5f)};
    });
}

std::vector<std::byte> srgb16_to_working(std::span<const uint16_t> rgba, uint32_t width, uint32_t halvings, const Primaries& primaries) {
    return to_working(rgba, width, halvings, primaries, [](uint16_t v) { return srgb_to_linear(float(v) / 65535); }, [](Vec3 c, float opacity) {
        return std::array<uint16_t, 4>{to_half(c.x), to_half(c.y), to_half(c.z), to_half(opacity)};
    });
}

Vec4 working_colour(Vec4 srgb) {
    static const Mat3 to_p3 = conversion(kSrgb, kDisplayP3);
    Vec3 c = to_p3.apply({srgb_to_linear(srgb.x), srgb_to_linear(srgb.y), srgb_to_linear(srgb.z)});
    return {c.x * srgb.w, c.y * srgb.w, c.z * srgb.w, srgb.w};
}

} // namespace dv::render
