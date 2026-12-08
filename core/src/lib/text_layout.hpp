#pragma once
// The text layout engine: paragraphs, bidi levels and script runs, shaping, line breaks and visual order.

#include <string_view>

#include <hb.h>

#include "davinci/lib/text.hpp"

namespace dv::text {

// OpenType's usual units per em, until a face reports its own.
inline constexpr unsigned kDefaultUpem = 1000;

// A HarfBuzz font at the style's weight, scaled to its units per em, and the payload it came from.
struct ShapingFont {
    hb_font_t* font = nullptr;
    Hash128 id;
    unsigned upem = kDefaultUpem;
};

// Lays utf8 out in one font; extent is the box it covers.
GlyphRuns lay_out(std::string_view utf8, const ShapingFont& font, const Style& style, Vec2& extent);

} // namespace dv::text
