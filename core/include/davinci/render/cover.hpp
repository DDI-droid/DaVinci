#pragma once
#include <array>
#include <cstdint>
#include <span>

#include "davinci/render/atlas.hpp"

// Per band of an hb-gpu blob, the x range pixels with coverage can lie in, so an item draws a quad per band.
namespace dv::render {

// hb-gpu's most bands each way (the Slug paper's cap).
constexpr uint32_t kMaxBands = 16;
// Two bands' x ranges per texel; the cover sits just before its blob in the atlas.
constexpr uint32_t kCoverTexels = kMaxBands / 2;

struct Cover {
    uint32_t hbands = 0;
    // Per band, in hb-gpu units, the x range of its curves and its neighbours'; lo > hi when there are none.
    std::array<std::array<int16_t, 2>, kMaxBands> strips{};
};

// The cover of an encoded blob, read the way hb-gpu's shader reads it.
Cover cover_of(std::span<const Texel> blob);
std::array<Texel, kCoverTexels> pack(const Cover& c);

} // namespace dv::render
