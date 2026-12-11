#pragma once
#include <array>
#include <cstdint>
#include <span>

#include "davinci/render/atlas.hpp"

// What the GPU scene needs to draw an hb-gpu shape tightly, worked out once from its encoded blob: for each of the
// blob's horizontal bands, the x range any pixel with coverage can lie in, and for each cell of its band grid
// (vertical band by horizontal band), whether every pixel there is outside, inside, or needs the curves.
namespace dv::render {

// hb-gpu's most bands each way (the Slug paper's cap).
constexpr uint32_t kMaxBands = 16;
// Two bands' x ranges per texel, then two bits per cell; the cover sits just before its blob in the atlas.
constexpr uint32_t kStripTexels = kMaxBands / 2;
constexpr uint32_t kCellBits = 2, kBitsPerTexel = 64;
constexpr uint32_t kCoverTexels = kStripTexels + kMaxBands * kMaxBands * kCellBits / kBitsPerTexel;

enum class CellClass : uint8_t { Outside = 0, Inside = 1, Edge = 2 };

struct Cover {
    uint32_t hbands = 0, vbands = 0;
    // Per horizontal band, in hb-gpu's 16-bit units: the least and greatest x of the curves in it and its two
    // neighbours, so pixels a curve's antialiasing reaches from the next band are kept; lo > hi when there are none.
    std::array<std::array<int16_t, 2>, kMaxBands> strips{};
    // Cell (vertical band v, horizontal band h) at h * kMaxBands + v. A cell is Edge when a curve's control points
    // reach it or a neighbouring cell, so a pixel in an Outside or Inside cell is at least a cell from every curve.
    std::array<CellClass, kMaxBands * kMaxBands> cells{};
};

// The cover of an encoded blob, read the way hb-gpu's shader reads it.
Cover cover_of(std::span<const Texel> blob);
std::array<Texel, kCoverTexels> pack(const Cover& c);

} // namespace dv::render
