#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

// Text: the machine whose tree holds it lays it out and stores the glyph runs; fonts, strings and layouts are payloads.
namespace dv::text {

// The layout engine's version; each laid-out text records the one that produced it.
inline constexpr uint32_t kLayoutVersion = 4;
// The oldest stored layout this build reads; raise it with any change to the stored form.
inline constexpr uint32_t kOldestReadableLayout = 4;
// The largest text size in board units; a larger or unusable style value lays out at a usable one.
inline constexpr float kMaxSize = 1 << 20;

// Room for a BCP 47 language tag such as "ja" or "sr-Latn", with its terminating zero.
inline constexpr size_t kLanguageBytes = 16;

// Start and End follow each paragraph's direction.
enum class Align : uint32_t { Left = 0, Center = 1, Right = 2, Start = 3, End = 4 };
// Auto takes each paragraph's direction from its first strong character, or the paragraph before when it has none.
enum class Direction : uint32_t { Auto = 0, LeftToRight = 1, RightToLeft = 2 };

struct Style {
    float size = 16;
    // Wrap width in board units; 0 means no wrapping.
    float max_width = 0;
    Vec4 color{0, 0, 0, 1};
    Align align = Align::Start;
    // Line spacing as a multiple of the font's own; 1 is the font's spacing.
    float line_spacing = 1;
    // Weight on a variable font's wght axis (400 regular, 700 bold); 0 keeps the font's default.
    float weight = 0;
    Direction direction = Direction::Auto;
    // Set by code for language-specific glyph forms and line breaks; none by default, never a device's locale.
    char language[kLanguageBytes] = {};
};

// Sets the style's language tag; false, changing nothing, when it does not fit.
bool set_language(Style& s, std::string_view bcp47);

struct Text {
    Hash128 utf8;
    Hash128 font;
    Hash128 layout;
    uint32_t nbytes = 0;
    Style style;
    Vec2 extent;
    uint32_t version = 0;
    uint32_t laid_out = 0;
    uint32_t layout_version = 0;
};

// A font glyphs are drawn from: its payload, at a weight on its wght axis (0 keeps the font's default).
struct Font {
    Hash128 payload;
    float weight;
};

// A glyph: its id in its font, its pen position (baseline, y down), the byte its cluster starts at, and its font's index.
struct Glyph {
    uint32_t id;
    float x, y;
    uint32_t cluster;
    uint32_t font;
};

// Glyphs of one size, script and direction, in visual order, for bytes [start, end) of the string.
struct Run {
    float size;
    // ISO 15924 tag, as HarfBuzz names scripts.
    uint32_t script;
    // Bidi embedding level; odd is right to left.
    uint32_t level;
    uint32_t first, count;
    uint32_t start, end;
};

// A line: its runs left to right, its baseline, and where what it shows starts and how wide it is; trailing spaces hang past it.
struct Line {
    float baseline;
    float left, width;
    uint32_t first, count;
    uint32_t start, end;
};

// A laid-out text as the renderer draws it, element-local and y down.
struct GlyphRuns {
    std::vector<Font> fonts;
    std::vector<Line> lines;
    std::vector<Run> runs;
    std::vector<Glyph> glyphs;
};

void register_types(World& w);
// The system dv.text.layout lays out, each step, the changed texts in this machine's tree; false when it is there already.
bool install(World& w);
Hash128 add_font(World& w, const void* data, size_t n);

Id create(World& w, std::string_view utf8, Hash128 font, const Style& style = {}, const Placement& at = {}, Id parent = {});
void set_text(World& w, Id id, std::string_view utf8);
// Sets the text if it still says `before`; else false, and it stays as somebody left it meanwhile.
bool set_if_unchanged(World& w, Id id, std::string_view before, std::string_view after);
void set_style(World& w, Id id, const Style& style);
std::string get_text(World& w, Id id);
// Lays the text out and stores it; the library does this for changed elements in this machine's tree.
bool layout(World& w, Id id);
// Its text or style changed since it was laid out, or its stored layout cannot be read: corrupt, lost, too old or too new.
bool needs_layout(World& w, Id id);
// The stored layout; empty while it has not arrived or when it cannot be read.
GlyphRuns glyph_runs(World& w, Id id);
// The bytes glyph runs are stored as, at this build's layout version.
std::vector<std::byte> encode(const GlyphRuns& g);
// The box its layout covers.
bool bounds(World& w, Id id, Bounds& out);

// The fonts kept for shaping, process-wide: past this many bytes of font data the least recently used go (a setting).
inline constexpr size_t kFontCacheBytes = size_t(64) << 20;
// Weights kept per font, so an animated weight cannot grow the cache.
inline constexpr size_t kFontWeightsKept = 8;
void set_font_cache_bytes(size_t bytes);
// What the font cache keeps now: bytes of font data, fonts, and their weights.
struct FontCacheUse {
    size_t bytes, fonts, weights;
};
FontCacheUse font_cache_use();

} // namespace dv::text

DV_FIELDS(dv::text::Style, size, max_width, color, align, line_spacing, weight, direction, language)
DV_FIELDS(dv::text::Text, utf8, font, layout, nbytes, style, extent, version, laid_out, layout_version)
DV_DELIVERY(dv::text::Text, ::dv::Delivery::Pushed, layout)
