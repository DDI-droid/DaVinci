#pragma once
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

// The outline atlas: shapes encoded by HarfBuzz's GPU encoder (hb-gpu, the Slug method), shared by every element drawn.
namespace dv::render {

// One encoded texel: four 16-bit integers, as hb-gpu writes them.
struct Texel {
    int16_t v[4];
};

// What a blob is keyed by: a glyph of a font payload at a weight, or one version of an outline.
struct AtlasKey {
    Hash128 source;
    uint64_t detail = 0;
    bool operator==(const AtlasKey& o) const { return source == o.source && detail == o.detail; }
};

struct AtlasKeyHash {
    size_t operator()(const AtlasKey& k) const { return size_t(k.source.lo ^ (k.source.hi * 31) ^ (k.detail * 0x9E3779B97F4A7C15ull)); }
};

// An encoded shape: where hb-gpu's texels start, with its cover (cover.hpp) in the kCoverTexels just before, and the
// box it covers in its own coordinates (min x, min y, max x, max y).
// A glyph's coordinates are its font's units, y up, and `scale` is the units per em; an outline's are its points' less
// `origin`, times `scale`.
struct Blob {
    uint32_t at = 0;
    uint32_t texels = 0;
    Vec4 box;
    Vec2 origin;
    float scale = 1;
};

enum class Found : uint8_t { Ready, Empty, Waiting, Refused };

struct Lookup {
    Found found = Found::Refused;
    const Blob* blob = nullptr;
    AtlasKey key;
    std::string why;
};

class Atlas {
public:
    Atlas();
    ~Atlas();
    Atlas(const Atlas&) = delete;
    Atlas& operator=(const Atlas&) = delete;

    // A glyph of the font payload at a weight on its wght axis (0 keeps the default); Waiting while the font is not here.
    Lookup glyph(World& w, Hash128 font, float weight, uint32_t glyph);
    // A closed outline, keyed by its version; its points are scaled so the box fills hb-gpu's 16-bit range.
    Lookup outline(Hash128 version, std::span<const Vec2> points);
    // Items hold the blobs they draw; a blob nothing holds stays for kKeepRenderings renderings, then goes.
    void hold(const AtlasKey& k);
    void release(const AtlasKey& k);
    void sweep(uint64_t rendering);

    std::span<const Texel> texels() const;
    // Texel ranges written since the last call, for the device copy.
    std::vector<std::pair<uint32_t, uint32_t>> take_written();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dv::render
