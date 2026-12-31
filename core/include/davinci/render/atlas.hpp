#pragma once
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

namespace dv {
class Loader;
}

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

// An encoded shape: where hb-gpu's texels start (its cover just before) and the box it covers in its own units.
struct Blob {
    uint32_t at = 0;
    uint32_t texels = 0;
    Vec4 box;
    Vec2 origin;
    float scale = 1;
};

// Texels and where they go in the device's atlas.
struct Written {
    uint32_t at = 0;
    std::vector<Texel> texels;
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
    // A closed outline, keyed by its version; its points are scaled so the box fills hb-gpu's 16-bit range. Waiting when there is no room; a little is kept for what is needed at once.
    Lookup outline(Hash128 version, std::span<const Vec2> points, bool at_once = true);
    // The same for an entity, encoded on the loader's threads: Waiting until `encoded` names it. At once if the entity gets another outline meanwhile.
    Lookup outline_beside(Loader& loader, Hash128 version, std::vector<Vec2> points, Id entity);
    // Nothing waits any more for what is encoded beside for the entity.
    void forget_beside(Id entity);
    std::function<void(Id)> encoded;
    // Items hold the blobs they draw; a blob nothing holds stays for kKeepRenderings renderings, then goes.
    void hold(const AtlasKey& k);
    void release(const AtlasKey& k);
    void sweep(uint64_t rendering);
    // The most GPU memory the outlines take, also while a larger buffer takes over from a smaller one; as much as they need until this is said.
    void at_most(uint64_t bytes);
    // The bytes of the last of those buffers, three quarters of that; 0 without a limit.
    uint64_t last_buffer() const;
    // Whether an outline that isn't needed at once finds no room, and whether there will soon be none.
    bool full() const;
    bool nearly_full() const;
    // Whether outlines occupy at least half the total limit.
    bool half_full() const;
    bool ordinary_full() const;
    bool pressure() const;
    // Whether some of the space kept for immediate work is in use.
    bool reserve_used() const;
    uint64_t reserve_events() const;
    uint64_t room_revision() const;
    // How many outlines and glyphs have found no room so far.
    uint64_t turned_away() const;
    // Whether one more is worth encoding beside: there is room for it after those that are being encoded, and they aren't too many already.
    bool takes_more() const;

    // One past the last texel in use.
    uint32_t end() const;
    // The texels written since the last call, in that order; the device then has the only copy.
    std::vector<Written> take_written();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace dv::render
