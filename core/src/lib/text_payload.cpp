#include "text_payload.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dv::text {

namespace {

// HarfBuzz's own limits on the glyphs a buffer can grow to (hb-limits.hh): per character, and never below the minimum.
constexpr uint64_t kMaxGlyphsPerChar = 512, kMinGlyphLimit = 65536;
// UAX #9's deepest embedding, 125, plus one implicit level.
constexpr uint32_t kMaxBidiLevel = 126;

struct Header {
    uint32_t layout_version, nfonts, nlines, nruns, nglyphs;
};

// Entries without padding are stored whole; Font, which has padding, field by field, so equal layouts are equal bytes.
template <class T> constexpr size_t kBytes = sizeof(T);
template <> constexpr size_t kBytes<Font> = sizeof(Hash128) + sizeof(float);
static_assert(sizeof(Header) == 5 * sizeof(uint32_t) && sizeof(Line) == 3 * sizeof(float) + 4 * sizeof(uint32_t));
static_assert(sizeof(Run) == sizeof(float) + 6 * sizeof(uint32_t) && sizeof(Glyph) == 2 * sizeof(float) + 3 * sizeof(uint32_t));

template <class T> void put(std::vector<std::byte>& out, const T& v) {
    const auto* b = reinterpret_cast<const std::byte*>(&v);
    out.insert(out.end(), b, b + sizeof(T));
}

void put(std::vector<std::byte>& out, const Font& f) {
    put(out, f.payload);
    put(out, f.weight);
}

template <class T> T get(const std::byte*& p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    p += sizeof(T);
    return v;
}

template <> Font get<Font>(const std::byte*& p) {
    Font f{};
    f.payload = get<Hash128>(p);
    f.weight = get<float>(p);
    return f;
}

template <class T> void put_all(std::vector<std::byte>& out, const std::vector<T>& v) {
    for (const T& e : v) put(out, e);
}

template <class T> void get_all(const std::byte*& p, std::vector<T>& v, uint32_t n) {
    v.resize(n);
    for (T& e : v) e = get<T>(p);
}

// One rule for every stored layout: its version is one this build reads and the text records the same one.
bool readable_version(const Header& h, const Expected& e) {
    return h.layout_version >= kOldestReadableLayout && h.layout_version <= kLayoutVersion && h.layout_version == e.layout_version;
}

// No more than its text can need, which caps the drawing a payload asks for: one line to a byte and one more, a run to a glyph.
bool sized_for_text(const Header& h, const Expected& e) {
    const uint64_t glyph_limit = std::max(kMaxGlyphsPerChar * e.nbytes, kMinGlyphLimit);
    return h.nlines >= 1 && h.nlines <= uint64_t(e.nbytes) + 1 && h.nglyphs <= glyph_limit && h.nruns <= h.nglyphs &&
           h.nfonts <= std::max<uint32_t>(h.nglyphs, 1) && (h.nglyphs == 0 || h.nfonts > 0);
}

// Every font is here, so its glyph count is known.
bool fonts_ok(const GlyphRuns& g, const Expected& e, std::vector<uint32_t>& glyph_counts) {
    for (const Font& f : g.fonts) {
        const std::optional<uint32_t> n = f.payload && std::isfinite(f.weight) && e.glyphs_in ? e.glyphs_in(f.payload) : std::nullopt;
        if (!n) return false;
        glyph_counts.push_back(*n);
    }
    return true;
}

// Lines in order and apart, inside the text, holding every run once and in order.
bool lines_ok(const GlyphRuns& g, uint32_t nbytes) {
    uint32_t run = 0, end = 0;
    for (const Line& l : g.lines) {
        if (l.first != run || uint64_t(l.first) + l.count > g.runs.size()) return false;
        if (l.start < end || l.start > l.end || l.end > nbytes) return false;
        if (!std::isfinite(l.baseline) || !std::isfinite(l.left) || !std::isfinite(l.width) || l.width < 0) return false;
        run += l.count;
        end = l.end;
    }
    return run == g.runs.size();
}

bool run_ok(const Run& r, const Line& l) {
    return r.count > 0 && r.start < r.end && r.start >= l.start && r.end <= l.end && r.level <= kMaxBidiLevel && std::isfinite(r.size) &&
           r.size > 0 && r.size <= kMaxSize;
}

// Runs inside their line and apart there, holding every glyph once and in order.
bool runs_ok(const GlyphRuns& g) {
    uint32_t glyph = 0;
    std::vector<std::pair<uint32_t, uint32_t>> spans;
    for (const Line& l : g.lines) {
        spans.clear();
        for (uint32_t i = l.first; i < l.first + l.count; ++i) {
            const Run& r = g.runs[i];
            if (r.first != glyph || uint64_t(r.first) + r.count > g.glyphs.size() || !run_ok(r, l)) return false;
            spans.push_back({r.start, r.end});
            glyph += r.count;
        }
        std::sort(spans.begin(), spans.end());
        for (size_t k = 1; k < spans.size(); ++k)
            if (spans[k].first < spans[k - 1].second) return false;
    }
    return glyph == g.glyphs.size();
}

// Each glyph is in its font (.notdef always is) and in its run's bytes, at a finite position.
bool glyphs_ok(const GlyphRuns& g, const std::vector<uint32_t>& glyph_counts) {
    for (const Run& r : g.runs)
        for (uint32_t k = r.first; k < r.first + r.count; ++k) {
            const Glyph& gl = g.glyphs[k];
            if (gl.font >= glyph_counts.size() || (gl.id != 0 && gl.id >= glyph_counts[gl.font])) return false;
            if (!std::isfinite(gl.x) || !std::isfinite(gl.y) || gl.cluster < r.start || gl.cluster >= r.end) return false;
        }
    return true;
}

} // namespace

std::vector<std::byte> encode(const GlyphRuns& g) {
    std::vector<std::byte> out;
    put(out, Header{kLayoutVersion, uint32_t(g.fonts.size()), uint32_t(g.lines.size()), uint32_t(g.runs.size()), uint32_t(g.glyphs.size())});
    put_all(out, g.fonts);
    put_all(out, g.lines);
    put_all(out, g.runs);
    put_all(out, g.glyphs);
    return out;
}

bool decode(std::span<const std::byte> in, const Expected& e, GlyphRuns& g) {
    if (in.size() < sizeof(Header)) return false;
    const std::byte* p = in.data();
    const Header h = get<Header>(p);
    const uint64_t size = sizeof(Header) + uint64_t(h.nfonts) * kBytes<Font> + uint64_t(h.nlines) * kBytes<Line> +
                          uint64_t(h.nruns) * kBytes<Run> + uint64_t(h.nglyphs) * kBytes<Glyph>;
    if (!readable_version(h, e) || in.size() != size || !sized_for_text(h, e)) return false;
    get_all(p, g.fonts, h.nfonts);
    get_all(p, g.lines, h.nlines);
    get_all(p, g.runs, h.nruns);
    get_all(p, g.glyphs, h.nglyphs);
    std::vector<uint32_t> glyph_counts;
    return fonts_ok(g, e, glyph_counts) && lines_ok(g, e.nbytes) && runs_ok(g) && glyphs_ok(g, glyph_counts);
}

} // namespace dv::text
