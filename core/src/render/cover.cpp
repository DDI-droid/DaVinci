#include "davinci/render/cover.hpp"

#include <algorithm>
#include <limits>
#include <vector>

namespace dv::render {

namespace {

// hb-gpu biases the offsets inside a blob into signed 16 bits; its header is two texels.
constexpr int kOffsetBias = 32768;
constexpr uint32_t kHeaderTexels = 2;
constexpr int16_t kNoX = std::numeric_limits<int16_t>::max(), kNoXEnd = std::numeric_limits<int16_t>::min();

// Band h's curves as hb-gpu's shader reaches them, its list then each curve's two texels, widen `out` to the least and
// greatest x of their control points; false when the blob is not what hb-gpu writes.
bool band_range(std::span<const Texel> blob, uint32_t h, std::array<int16_t, 2>& out) {
    auto fits = [&](int at, int n) { return at >= 0 && size_t(at) + size_t(n) <= blob.size(); };
    const Texel& b = blob[kHeaderTexels + h];
    int list = b.v[1] + kOffsetBias, count = b.v[0];
    if (count < 0 || !fits(list, count)) return false;
    for (int i = 0; i < count; ++i) {
        int at = blob[size_t(list + i)].v[0] + kOffsetBias;
        if (!fits(at, 2)) return false;
        const Texel& p12 = blob[size_t(at)];
        const Texel& p3 = blob[size_t(at) + 1];
        out = {std::min({out[0], p12.v[0], p12.v[2], p3.v[0]}), std::max({out[1], p12.v[0], p12.v[2], p3.v[0]})};
    }
    return true;
}

} // namespace

Cover cover_of(std::span<const Texel> blob) {
    Cover out;
    for (auto& s : out.strips) s = {kNoX, kNoXEnd};
    if (blob.size() < kHeaderTexels) return out;
    int hbands = blob[1].v[0], vbands = blob[1].v[1];
    if (hbands < 1 || hbands > int(kMaxBands) || vbands < 1 || blob.size() < kHeaderTexels + size_t(hbands + vbands)) return out;
    std::vector<std::array<int16_t, 2>> own(static_cast<size_t>(hbands), {kNoX, kNoXEnd});
    for (uint32_t h = 0; h < uint32_t(hbands); ++h)
        if (!band_range(blob, h, own[h])) return out;
    out.hbands = uint32_t(hbands);
    for (uint32_t h = 0; h < out.hbands; ++h)
        for (uint32_t n = h ? h - 1 : 0; n <= std::min(h + 1, out.hbands - 1); ++n)
            out.strips[h] = {std::min(out.strips[h][0], own[n][0]), std::max(out.strips[h][1], own[n][1])};
    return out;
}

std::array<Texel, kCoverTexels> pack(const Cover& c) {
    std::array<Texel, kCoverTexels> out{};
    for (uint32_t b = 0; b < kMaxBands; ++b) {
        Texel& t = out[b / 2];
        t.v[(b % 2) * 2] = c.strips[b][0];
        t.v[(b % 2) * 2 + 1] = c.strips[b][1];
    }
    return out;
}

} // namespace dv::render
