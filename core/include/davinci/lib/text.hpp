#pragma once
#include <string>
#include <string_view>

#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

// Text: its owner lays it out and stores the positioned glyphs; fonts, strings and layouts are payloads.
namespace dv::text {

enum class Align : uint32_t { Left = 0, Center = 1, Right = 2 };

struct Style {
    float size = 16;
    // Wrap width in board units; 0 means no wrapping.
    float max_width = 0;
    Vec4 color{0, 0, 0, 1};
    Align align = Align::Left;
    // Line spacing as a multiple of the font's own; 1 is the font's spacing.
    float line_spacing = 1;
    // Weight on a variable font's wght axis (400 regular, 700 bold); 0 keeps the font's default.
    float weight = 0;
};

struct Text {
    Hash128 utf8;
    Hash128 font;
    Hash128 layout;
    uint32_t nbytes = 0;
    uint32_t nglyphs = 0;
    Style style;
    Vec2 extent;
    uint32_t version = 0;
    uint32_t laid_out = 0;
};

// One entry of a layout payload: glyph id in the font and its pen position (baseline, y down) in board units.
struct Glyph {
    uint32_t id;
    float x, y;
    uint32_t cluster;
};

void register_types(World& w);
Hash128 add_font(World& w, const void* data, size_t n);

Id create(World& w, std::string_view utf8, Hash128 font, const Style& style = {}, const Placement& at = {}, Id parent = {});
void set_text(World& w, Id id, std::string_view utf8);
void set_style(World& w, Id id, const Style& style);
std::string get_text(World& w, Id id);
// Lays the text out and stores it; the library does this for changed elements this device owns.
bool layout(World& w, Id id);
std::vector<Glyph> glyphs(World& w, Id id);
// The box its layout covers.
bool bounds(World& w, Id id, Bounds& out);

} // namespace dv::text

DV_FIELDS(dv::text::Style, size, max_width, color, align, line_spacing, weight)
DV_FIELDS(dv::text::Text, utf8, font, layout, nbytes, nglyphs, style, extent, version, laid_out)
