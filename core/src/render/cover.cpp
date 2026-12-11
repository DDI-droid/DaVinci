#include "davinci/render/cover.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <vector>

namespace dv::render {

namespace {

// hb-gpu stores coordinates as 16-bit integers at this many steps per unit, and offsets biased into signed 16 bits.
constexpr float kUnits = 4;
constexpr int kOffsetBias = 32768;
constexpr uint32_t kHeaderTexels = 2;
// hb-gpu's floor on an extent when it scales positions into bands.
constexpr float kMinExtent = 1.0f / 65536.0f;
constexpr int16_t kNoX = std::numeric_limits<int16_t>::max(), kNoXEnd = std::numeric_limits<int16_t>::min();
// hb-gpu's root code table and the bit for a curve's second root.
constexpr uint32_t kRootTable = 0x2E74u, kRootMask = 0x0101u, kSecondRoot = 0x0100u;

struct Curve {
    int16_t raw[6];
    float at(int i) const { return float(raw[i]) / kUnits; }
};

// The band grid as hb-gpu's shader works out a pixel's band.
struct Grid {
    float min_x = 0, min_y = 0, scale_x = 0, scale_y = 0;
    uint32_t vbands = 0, hbands = 0;

    uint32_t column(float x) const { return index(x * scale_x - min_x * scale_x, vbands); }
    uint32_t row(float y) const { return index(y * scale_y - min_y * scale_y, hbands); }
    float centre_x(uint32_t v) const { return min_x + (float(v) + 0.5f) / scale_x; }
    float centre_y(uint32_t h) const { return min_y + (float(h) + 0.5f) / scale_y; }

    static uint32_t index(float at, uint32_t n) { return uint32_t(std::clamp(int(std::floor(at)), 0, int(n) - 1)); }
};

// The blob's curves as hb-gpu's shader reaches them: each horizontal band's list, then each curve's two texels.
class Reader {
public:
    explicit Reader(std::span<const Texel> blob) : blob_(blob) {}

    bool fits(int at, int n = 1) const { return at >= 0 && size_t(at) + size_t(n) <= blob_.size(); }
    const Texel& texel(int at) const { return blob_[size_t(at)]; }

    // The texel offsets of band h's curves; false when the blob is not what hb-gpu writes.
    bool band(uint32_t h, std::vector<int>& out) const {
        const Texel& b = texel(int(kHeaderTexels + h));
        int list = b.v[1] + kOffsetBias, count = b.v[0];
        if (count < 0 || !fits(list, count)) return false;
        for (int i = 0; i < count; ++i) {
            int at = texel(list + i).v[0] + kOffsetBias;
            if (!fits(at, 2)) return false;
            out.push_back(at);
        }
        return true;
    }

    Curve curve(int at) const {
        const Texel& a = texel(at);
        const Texel& b = texel(at + 1);
        return {{a.v[0], a.v[1], a.v[2], a.v[3], b.v[0], b.v[1]}};
    }

private:
    std::span<const Texel> blob_;
};

uint32_t root_code(float y1, float y2, float y3) {
    uint32_t i1 = std::bit_cast<uint32_t>(y1) >> 31u, i2 = std::bit_cast<uint32_t>(y2) >> 30u, i3 = std::bit_cast<uint32_t>(y3) >> 29u;
    uint32_t shift = (i2 & 2u) | (i1 & ~2u);
    shift = (i3 & 4u) | (shift & ~4u);
    return (kRootTable >> shift) & kRootMask;
}

// The winding of a rightward ray from (x, y), as hb-gpu's horizontal ray counts it far from every curve.
int winding(const std::vector<Curve>& curves, float x, float y) {
    int w = 0;
    for (const Curve& c : curves) {
        float p1x = c.at(0) - x, p1y = c.at(1) - y, p2y = c.at(3) - y, p3y = c.at(5) - y;
        uint32_t code = root_code(p1y, p2y, p3y);
        if (!code) continue;
        float ax = c.at(0) - c.at(2) * 2 + c.at(4), ay = c.at(1) - c.at(3) * 2 + c.at(5);
        float bx = c.at(0) - c.at(2), by = c.at(1) - c.at(3);
        float t1 = 0, t2 = 0;
        if (ay != 0) {
            float d = std::sqrt(std::max(by * by - ay * p1y, 0.0f));
            t1 = (by - d) / ay;
            t2 = (by + d) / ay;
        } else if (by != 0) {
            t1 = t2 = p1y * (0.5f / by);
        }
        float r1 = (ax * t1 - bx * 2) * t1 + p1x, r2 = (ax * t2 - bx * 2) * t2 + p1x;
        if (code & 1u) w += r1 > 0;
        if (code & kSecondRoot) w -= r2 > 0;
    }
    return w;
}

void mark_edges(const Grid& g, const std::vector<Curve>& curves, std::vector<uint8_t>& edge) {
    for (const Curve& c : curves) {
        float lo_x = std::min({c.at(0), c.at(2), c.at(4)}), hi_x = std::max({c.at(0), c.at(2), c.at(4)});
        float lo_y = std::min({c.at(1), c.at(3), c.at(5)}), hi_y = std::max({c.at(1), c.at(3), c.at(5)});
        for (uint32_t h = g.row(lo_y); h <= g.row(hi_y); ++h)
            for (uint32_t v = g.column(lo_x); v <= g.column(hi_x); ++v) edge[h * g.vbands + v] = 1;
    }
}

bool near_edge(const Grid& g, const std::vector<uint8_t>& edge, uint32_t v, uint32_t h) {
    for (uint32_t y = h ? h - 1 : 0; y <= std::min(h + 1, g.hbands - 1); ++y)
        for (uint32_t x = v ? v - 1 : 0; x <= std::min(v + 1, g.vbands - 1); ++x)
            if (edge[y * g.vbands + x]) return true;
    return false;
}

} // namespace

Cover cover_of(std::span<const Texel> blob) {
    Cover out;
    for (auto& s : out.strips) s = {kNoX, kNoXEnd};
    Reader r(blob);
    if (!r.fits(0, int(kHeaderTexels))) return out;
    const Texel& ext = r.texel(0);
    int hbands = r.texel(1).v[0], vbands = r.texel(1).v[1];
    if (hbands < 1 || vbands < 1 || hbands > int(kMaxBands) || vbands > int(kMaxBands) || !r.fits(int(kHeaderTexels), hbands + vbands)) return out;

    std::vector<std::vector<int>> bands(static_cast<size_t>(hbands));
    for (uint32_t h = 0; h < uint32_t(hbands); ++h)
        if (!r.band(h, bands[h])) return out;
    std::vector<int> all;
    for (const auto& b : bands) all.insert(all.end(), b.begin(), b.end());
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    std::vector<Curve> curves;
    for (int at : all) curves.push_back(r.curve(at));

    out.hbands = uint32_t(hbands);
    out.vbands = uint32_t(vbands);
    std::vector<std::array<int16_t, 2>> own(size_t(hbands), {kNoX, kNoXEnd});
    for (uint32_t h = 0; h < out.hbands; ++h)
        for (int at : bands[h]) {
            Curve c = r.curve(at);
            own[h] = {std::min({own[h][0], c.raw[0], c.raw[2], c.raw[4]}), std::max({own[h][1], c.raw[0], c.raw[2], c.raw[4]})};
        }
    for (uint32_t h = 0; h < out.hbands; ++h)
        for (uint32_t n = h ? h - 1 : 0; n <= std::min(h + 1, out.hbands - 1); ++n)
            out.strips[h] = {std::min(out.strips[h][0], own[n][0]), std::max(out.strips[h][1], own[n][1])};

    Grid g;
    g.min_x = float(ext.v[0]) / kUnits;
    g.min_y = float(ext.v[1]) / kUnits;
    g.vbands = out.vbands;
    g.hbands = out.hbands;
    g.scale_x = float(vbands) / std::max(float(ext.v[2]) / kUnits - g.min_x, kMinExtent);
    g.scale_y = float(hbands) / std::max(float(ext.v[3]) / kUnits - g.min_y, kMinExtent);
    std::vector<uint8_t> edge(size_t(hbands) * size_t(vbands), 0);
    mark_edges(g, curves, edge);
    for (uint32_t h = 0; h < g.hbands; ++h)
        for (uint32_t v = 0; v < g.vbands; ++v) {
            CellClass& cell = out.cells[h * kMaxBands + v];
            if (near_edge(g, edge, v, h)) cell = CellClass::Edge;
            else cell = winding(curves, g.centre_x(v), g.centre_y(h)) ? CellClass::Inside : CellClass::Outside;
        }
    return out;
}

std::array<Texel, kCoverTexels> pack(const Cover& c) {
    std::array<Texel, kCoverTexels> out{};
    for (uint32_t b = 0; b < kMaxBands; ++b) {
        Texel& t = out[b / 2];
        t.v[(b % 2) * 2] = c.strips[b][0];
        t.v[(b % 2) * 2 + 1] = c.strips[b][1];
    }
    constexpr uint32_t kBitsPerValue = 16;
    for (uint32_t i = 0; i < c.cells.size(); ++i) {
        uint32_t bit = i * kCellBits;
        Texel& t = out[kStripTexels + bit / kBitsPerTexel];
        uint32_t in = bit % kBitsPerTexel;
        int16_t& value = t.v[in / kBitsPerValue];
        value = std::bit_cast<int16_t>(uint16_t(std::bit_cast<uint16_t>(value) | (uint32_t(c.cells[i]) << (in % kBitsPerValue))));
    }
    return out;
}

} // namespace dv::render
