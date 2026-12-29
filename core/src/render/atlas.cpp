#include "davinci/render/atlas.hpp"

#include <hb-gpu.h>
#include <hb.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>

#include "davinci/payloads.hpp"
#include "davinci/render/cover.hpp"
#include "davinci/render/renderer.hpp"
#include "ranges.hpp"

namespace dv::render {

namespace {

// hb-gpu stores 16-bit coordinates at 4 steps per unit, so about +/-8191 units; outlines fill most of that.
constexpr float kShapeHalf = 8000;
// An outline's em for hb-gpu's pixels-per-em, which picks its extra samples: the whole box.
constexpr int kShapeEm = int(2 * kShapeHalf);
constexpr hb_tag_t kWeightAxis = HB_TAG('w', 'g', 'h', 't');

uint64_t glyph_detail(float weight, uint32_t glyph) { return (uint64_t(std::bit_cast<uint32_t>(weight)) << 32) | glyph; }

// A font payload's HarfBuzz face, with one font per weight at the same variation coordinates shaping uses.
struct Font {
    std::shared_ptr<const PayloadBytes> bytes;
    hb_blob_t* blob = nullptr;
    hb_face_t* face = nullptr;
    std::map<float, hb_font_t*> by_weight;

    ~Font() {
        for (auto& [weight, font] : by_weight) hb_font_destroy(font);
        if (face) hb_face_destroy(face);
        if (blob) hb_blob_destroy(blob);
    }
    hb_font_t* at(float weight) {
        auto it = by_weight.find(weight);
        if (it != by_weight.end()) return it->second;
        hb_font_t* f = hb_font_create(face);
        unsigned upem = hb_face_get_upem(face);
        hb_font_set_scale(f, int(upem), int(upem));
        if (weight > 0) {
            hb_variation_t v{kWeightAxis, weight};
            hb_font_set_variations(f, &v, 1);
        }
        return by_weight.emplace(weight, f).first->second;
    }
};

Vec4 box_of(const hb_glyph_extents_t& e) {
    return {float(e.x_bearing), float(e.y_bearing + e.height), float(e.x_bearing + e.width), float(e.y_bearing)};
}

} // namespace

struct Atlas::Impl {
    struct Entry {
        Blob blob;
        uint32_t holders = 0;
        uint64_t idle_since = 0;
    };
    std::unordered_map<AtlasKey, Entry, AtlasKeyHash> entries;
    std::unordered_map<Hash128, std::unique_ptr<Font>, Hash128Hash> fonts;
    Ranges ranges;
    std::vector<Written> written;
    uint64_t rendering = 0;
    hb_gpu_draw_t* draw = hb_gpu_draw_create_or_fail();

    ~Impl() {
        if (draw) hb_gpu_draw_destroy(draw);
    }

    Font* font(World& w, Hash128 h) {
        auto it = fonts.find(h);
        if (it != fonts.end()) return it->second.get();
        if (!w.payloads().fetch(h, w.step_number())) return nullptr;
        auto f = std::make_unique<Font>();
        f->bytes = w.payloads().share(h);
        f->blob = hb_blob_create(reinterpret_cast<const char*>(f->bytes->data()), unsigned(f->bytes->size()), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
        f->face = hb_face_create(f->blob, 0);
        return fonts.emplace(h, std::move(f)).first->second.get();
    }

    // Room for texels on their way to the device, in one piece with the last that were written when they follow those.
    std::span<Texel> write(uint32_t at, uint32_t n) {
        if (written.empty() || written.back().at + written.back().texels.size() != at) written.push_back({at, {}});
        std::vector<Texel>& texels = written.back().texels;
        texels.resize(texels.size() + n);
        return std::span(texels).last(n);
    }

    // Stores what the encoder holds under k; empty when it held no curves.
    Lookup store(const AtlasKey& k, Blob blob) {
        hb_glyph_extents_t extents{};
        hb_blob_t* encoded = hb_gpu_draw_encode(draw, &extents);
        if (!encoded) return {Found::Refused, nullptr, k, "the shape is too large or too complex for hb-gpu"};
        unsigned bytes = 0;
        const char* data = hb_blob_get_data(encoded, &bytes);
        blob.texels = bytes / sizeof(Texel);
        blob.box = box_of(extents);
        if (blob.texels) {
            uint32_t first = ranges.take(kCoverTexels + blob.texels);
            blob.at = first + kCoverTexels;
            const std::span<Texel> to = write(first, kCoverTexels + blob.texels), shape = to.subspan(kCoverTexels);
            std::memcpy(shape.data(), data, shape.size_bytes());
            std::array<Texel, kCoverTexels> cover = pack(cover_of(shape));
            std::copy(cover.begin(), cover.end(), to.begin());
            hb_gpu_draw_recycle_blob(draw, encoded);
        } else {
            hb_blob_destroy(encoded);
        }
        Entry& e = entries[k];
        e.blob = blob;
        e.idle_since = rendering;
        return {blob.texels ? Found::Ready : Found::Empty, &e.blob, k, {}};
    }

    Lookup found(const AtlasKey& k, const Entry& e) const { return {e.blob.texels ? Found::Ready : Found::Empty, &e.blob, k, {}}; }
};

Atlas::Atlas() : impl_(std::make_unique<Impl>()) {}
Atlas::~Atlas() = default;

Lookup Atlas::glyph(World& w, Hash128 font, float weight, uint32_t glyph) {
    AtlasKey k{font, glyph_detail(weight, glyph)};
    if (auto it = impl_->entries.find(k); it != impl_->entries.end()) return impl_->found(k, it->second);
    Font* f = impl_->font(w, font);
    if (!f) return {Found::Waiting, nullptr, k, "the font is not here yet"};
    if (!impl_->draw) return {Found::Refused, nullptr, k, "HarfBuzz's GPU encoder did not start"};
    Blob blob;
    blob.scale = float(hb_face_get_upem(f->face));
    // A glyph without an outline draws nothing, as one with an empty outline does.
    if (!hb_gpu_draw_glyph_or_fail(impl_->draw, f->at(weight), glyph)) hb_gpu_draw_clear(impl_->draw);
    return impl_->store(k, blob);
}

Lookup Atlas::outline(Hash128 version, std::span<const Vec2> points) {
    AtlasKey k{version, 0};
    if (auto it = impl_->entries.find(k); it != impl_->entries.end()) return impl_->found(k, it->second);
    Vec2 lo{INFINITY, INFINITY}, hi{-INFINITY, -INFINITY};
    for (const Vec2& p : points) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
    }
    float half = std::max(hi.x - lo.x, hi.y - lo.y) / 2;
    Blob blob;
    blob.origin = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2};
    blob.scale = half > 0 && std::isfinite(half) ? kShapeHalf / half : 0;
    if (!impl_->draw) return {Found::Refused, nullptr, k, "HarfBuzz's GPU encoder did not start"};
    hb_gpu_draw_set_scale(impl_->draw, kShapeEm, kShapeEm);
    if (points.size() >= 3 && blob.scale > 0) {
        hb_draw_funcs_t* funcs = hb_gpu_draw_get_funcs(impl_->draw);
        hb_draw_state_t st = HB_DRAW_STATE_DEFAULT;
        auto at = [&](Vec2 p) { return Vec2{(p.x - blob.origin.x) * blob.scale, (p.y - blob.origin.y) * blob.scale}; };
        Vec2 first = at(points[0]);
        hb_draw_move_to(funcs, impl_->draw, &st, first.x, first.y);
        for (size_t i = 1; i < points.size(); ++i) {
            Vec2 p = at(points[i]);
            hb_draw_line_to(funcs, impl_->draw, &st, p.x, p.y);
        }
        hb_draw_close_path(funcs, impl_->draw, &st);
    }
    return impl_->store(k, blob);
}

void Atlas::hold(const AtlasKey& k) {
    if (auto it = impl_->entries.find(k); it != impl_->entries.end()) ++it->second.holders;
}

void Atlas::release(const AtlasKey& k) {
    auto it = impl_->entries.find(k);
    if (it == impl_->entries.end() || it->second.holders == 0) return;
    if (--it->second.holders == 0) it->second.idle_since = impl_->rendering;
}

void Atlas::sweep(uint64_t rendering) {
    impl_->rendering = rendering;
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
        const Impl::Entry& e = it->second;
        if (e.holders == 0 && rendering - e.idle_since > kKeepRenderings) {
            if (e.blob.texels) impl_->ranges.give(e.blob.at - kCoverTexels, kCoverTexels + e.blob.texels);
            it = impl_->entries.erase(it);
        } else {
            ++it;
        }
    }
}

uint32_t Atlas::end() const { return impl_->ranges.end(); }

std::vector<Written> Atlas::take_written() { return std::exchange(impl_->written, {}); }

} // namespace dv::render
