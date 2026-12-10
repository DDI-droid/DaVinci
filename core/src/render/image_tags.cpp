#include "image_tags.hpp"

#include <stb_image.h>

#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

namespace dv::render {

namespace {

constexpr std::string_view kPngSignature{"\x89PNG\r\n\x1a\n", 8};
constexpr size_t kPngChunkHead = 8, kPngChunkCrc = 4;
// cICP colour primaries (ITU-T H.273) 12 is Display P3 (SMPTE EG 432-1); the rest read as sRGB.
constexpr uint8_t kCicpDisplayP3 = 12;
constexpr uint8_t kJpegMarker = 0xFF, kJpegStart = 0xD8, kJpegApp2 = 0xE2, kJpegScan = 0xDA;
constexpr std::string_view kIccTag{"ICC_PROFILE\0", 12};
constexpr size_t kIccSequenceBytes = 2;
constexpr size_t kIccHeader = 128, kIccTagEntry = 12, kIccXyzValues = 8;
constexpr double kS15Fixed16 = 65536.0;
// ICC colorants (D50) of Apple's Display P3 profile, and how close a profile's must be to count as it.
constexpr std::array<std::array<double, 3>, 3> kDisplayP3Colorants = {{{0.515121, 0.241196, -0.001053}, {0.291977, 0.692245, 0.041885}, {0.157104, 0.066574, 0.784073}}};
constexpr double kColorantTolerance = 0.003;

uint32_t be32(const std::byte* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]); }
uint16_t be16(const std::byte* p) { return uint16_t(uint32_t(p[0]) << 8 | uint32_t(p[1])); }

// The red, green and blue colorants an ICC profile's rXYZ, gXYZ and bXYZ tags give; false when it lacks one.
bool colorants(std::span<const std::byte> icc, std::array<std::array<double, 3>, 3>& out) {
    if (icc.size() < kIccHeader + 4) return false;
    uint32_t tags = be32(icc.data() + kIccHeader);
    if (tags > (icc.size() - kIccHeader - 4) / kIccTagEntry) return false;
    const char* names[3] = {"rXYZ", "gXYZ", "bXYZ"};
    int found = 0;
    for (uint32_t t = 0; t < tags; ++t) {
        const std::byte* e = icc.data() + kIccHeader + 4 + size_t(t) * kIccTagEntry;
        uint32_t offset = be32(e + 4), size = be32(e + 8);
        for (int c = 0; c < 3; ++c) {
            if (std::memcmp(e, names[c], 4) != 0) continue;
            if (size < kIccXyzValues + 12 || offset > icc.size() || icc.size() - offset < kIccXyzValues + 12) return false;
            for (int k = 0; k < 3; ++k) out[size_t(c)][size_t(k)] = double(int32_t(be32(icc.data() + offset + kIccXyzValues + 4 * k))) / kS15Fixed16;
            ++found;
        }
    }
    return found == 3;
}

Primaries from_icc(std::span<const std::byte> icc) {
    std::array<std::array<double, 3>, 3> c{};
    if (!colorants(icc, c)) return kSrgb;
    for (size_t i = 0; i < 3; ++i)
        for (size_t k = 0; k < 3; ++k)
            if (std::fabs(c[i][k] - kDisplayP3Colorants[i][k]) > kColorantTolerance) return kSrgb;
    return kDisplayP3;
}

// A PNG's iCCP chunk: a name, a zero, the method, then the zlib-compressed profile.
Primaries from_iccp(std::span<const std::byte> data) {
    const std::byte* zero = static_cast<const std::byte*>(std::memchr(data.data(), 0, data.size()));
    if (!zero || size_t(zero - data.data()) + 2 > data.size()) return kSrgb;
    const char* compressed = reinterpret_cast<const char*>(zero + 2);
    int compressed_len = int(data.size() - size_t(zero - data.data()) - 2), len = 0;
    char* icc = stbi_zlib_decode_malloc(compressed, compressed_len, &len);
    if (!icc) return kSrgb;
    Primaries p = from_icc(std::span(reinterpret_cast<const std::byte*>(icc), size_t(len)));
    std::free(icc);
    return p;
}

bool is_png(std::span<const std::byte> bytes) {
    return bytes.size() >= kPngSignature.size() && std::memcmp(bytes.data(), kPngSignature.data(), kPngSignature.size()) == 0;
}

Primaries png_primaries(std::span<const std::byte> png) {
    for (size_t at = kPngSignature.size(); at + kPngChunkHead <= png.size();) {
        uint32_t length = be32(png.data() + at);
        if (length > png.size() - at - kPngChunkHead) break;
        std::string_view type(reinterpret_cast<const char*>(png.data() + at + 4), 4);
        std::span<const std::byte> data = png.subspan(at + kPngChunkHead, length);
        if (type == "cICP" && length >= 1) {
            uint8_t primaries = uint8_t(data[0]);
            return primaries == kCicpDisplayP3 ? kDisplayP3 : kSrgb;
        }
        if (type == "iCCP") return from_iccp(data);
        if (type == "IDAT" || type == "IEND") break;
        at += kPngChunkHead + length + kPngChunkCrc;
    }
    return kSrgb;
}

// A JPEG's profile in its first APP2 ICC_PROFILE segment, when the profile fits in one.
Primaries jpeg_primaries(std::span<const std::byte> jpeg) {
    for (size_t at = 2; at + 4 <= jpeg.size();) {
        if (uint8_t(jpeg[at]) != kJpegMarker) break;
        uint8_t marker = uint8_t(jpeg[at + 1]);
        if (marker == kJpegScan) break;
        size_t length = be16(jpeg.data() + at + 2);
        if (length < 2 || at + 2 + length > jpeg.size()) break;
        std::span<const std::byte> body = jpeg.subspan(at + 4, length - 2);
        if (marker == kJpegApp2 && body.size() > kIccTag.size() + kIccSequenceBytes &&
            std::memcmp(body.data(), kIccTag.data(), kIccTag.size()) == 0)
            return from_icc(body.subspan(kIccTag.size() + kIccSequenceBytes));
        at += 2 + length;
    }
    return kSrgb;
}

} // namespace

Primaries image_primaries(std::span<const std::byte> encoded) {
    if (is_png(encoded)) return png_primaries(encoded);
    if (encoded.size() >= 2 && uint8_t(encoded[0]) == kJpegMarker && uint8_t(encoded[1]) == kJpegStart) return jpeg_primaries(encoded);
    return kSrgb;
}

bool png_size(std::span<const std::byte> encoded, uint32_t& width, uint32_t& height) {
    constexpr size_t kIhdrData = kPngSignature.size() + kPngChunkHead, kIhdrSizes = 8;
    if (!is_png(encoded) || encoded.size() < kIhdrData + kIhdrSizes) return false;
    if (std::string_view(reinterpret_cast<const char*>(encoded.data() + kPngSignature.size() + 4), 4) != "IHDR") return false;
    width = be32(encoded.data() + kIhdrData);
    height = be32(encoded.data() + kIhdrData + 4);
    return true;
}

} // namespace dv::render
