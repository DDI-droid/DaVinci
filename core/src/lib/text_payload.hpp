#pragma once
// The stored layout: a header naming its layout version, then its fonts, lines, runs and glyphs.

#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "davinci/lib/text.hpp"

namespace dv::text {

// What a stored layout must agree with: the version and length its text records, and how many glyphs its fonts have.
struct Expected {
    uint32_t layout_version = 0;
    uint32_t nbytes = 0;
    // Nothing while the font is not here.
    std::function<std::optional<uint32_t>(Hash128)> glyphs_in;
};

// The glyph runs in the bytes, when they are a layout this build reads and every part of them makes sense.
bool decode(std::span<const std::byte> in, const Expected& e, GlyphRuns& out);

} // namespace dv::text
