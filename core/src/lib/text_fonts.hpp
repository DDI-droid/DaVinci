#pragma once
// The fonts text shapes with: HarfBuzz faces made from font payloads, the least recently used let go past a byte budget.

#include <memory>
#include <optional>

#include <hb.h>

#include "davinci/payloads.hpp"

namespace dv::text {

struct HbFontRelease {
    void operator()(hb_font_t* f) const { hb_font_destroy(f); }
};
// A HarfBuzz font held by its user; it stays valid when the cache lets its face go.
using HbFont = std::unique_ptr<hb_font_t, HbFontRelease>;

// What a face says about itself without shaping.
struct FaceInfo {
    unsigned upem;
    uint32_t glyphs;
};

struct Shaping {
    HbFont font;
    FaceInfo info;
};

// The payload's face, loaded when it is not kept; nothing while the payload is not here.
std::optional<FaceInfo> face_info(Payloads& p, Hash128 font);
// The payload's font at a weight on its wght axis (0 keeps its default).
std::optional<Shaping> shaping_font(Payloads& p, Hash128 font, float weight);

} // namespace dv::text
