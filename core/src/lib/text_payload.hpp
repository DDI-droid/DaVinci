#pragma once
// The stored layout: a header naming its layout version, then its fonts, lines, runs and glyphs.

#include <span>
#include <vector>

#include "davinci/lib/text.hpp"

namespace dv::text {

// What a stored layout must agree with.
struct Expected {
    uint32_t layout_version = 0;
};

// The glyph runs in the bytes, when they are a layout this build reads and they check out.
bool decode(std::span<const std::byte> in, const Expected& e, GlyphRuns& out);

} // namespace dv::text
