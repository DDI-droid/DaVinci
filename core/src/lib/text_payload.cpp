#include "text_payload.hpp"

#include <cstring>

namespace dv::text {

namespace {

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

// Every line's runs, every run's glyphs and every glyph's font lie inside the payload.
bool consistent(const GlyphRuns& g) {
    for (const Line& l : g.lines)
        if (uint64_t(l.first) + l.count > g.runs.size()) return false;
    for (const Run& r : g.runs)
        if (uint64_t(r.first) + r.count > g.glyphs.size()) return false;
    for (const Glyph& gl : g.glyphs)
        if (gl.font >= g.fonts.size()) return false;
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
    if (!readable_version(h, e) || in.size() != size) return false;
    get_all(p, g.fonts, h.nfonts);
    get_all(p, g.lines, h.nlines);
    get_all(p, g.runs, h.nruns);
    get_all(p, g.glyphs, h.nglyphs);
    return consistent(g);
}

} // namespace dv::text
