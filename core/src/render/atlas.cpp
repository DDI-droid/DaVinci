#include "davinci/render/atlas.hpp"

#include <hb-gpu.h>
#include <hb.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <unordered_map>
#include <utility>

#include "davinci/lib/loader.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/cover.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/steady.hpp"
#include "ranges.hpp"

namespace dv::render {

namespace {

// hb-gpu stores 16-bit coordinates at 4 steps per unit, so about +/-8191 units; outlines fill most of that.
constexpr float kShapeHalf = 8000;
// An outline's em for hb-gpu's pixels-per-em, which picks its extra samples: the whole box.
constexpr int kShapeEm = int(2 * kShapeHalf);
constexpr hb_tag_t kWeightAxis = HB_TAG('w', 'g', 'h', 't');
constexpr const char* kNoEncoder = "HarfBuzz's GPU encoder did not start";
// Of the room there is, the last one in so many is kept for outlines that are needed at once; with one in so many left, it is nearly full.
constexpr uint64_t kKept = 16, kNearlyFull = 4;
// More than what the loader's threads get done between two frames only grows old there.
constexpr size_t kMostBeside = 1000;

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

// A shape as the atlas takes it: its cover and then hb-gpu's texels, none when it held no curves.
struct Encoded {
    Blob blob;
    std::vector<Texel> texels;
    std::string refused;
};

// What the encoder was given to draw, of which `blob` says the origin and scale.
Encoded encode(hb_gpu_draw_t* draw, Blob blob) {
    hb_glyph_extents_t extents{};
    hb_blob_t* encoded = hb_gpu_draw_encode(draw, &extents);
    if (!encoded) return {blob, {}, "the shape is too large or too complex for hb-gpu"};
    unsigned bytes = 0;
    const char* data = hb_blob_get_data(encoded, &bytes);
    blob.texels = bytes / sizeof(Texel);
    blob.box = box_of(extents);
    if (!blob.texels) {
        hb_blob_destroy(encoded);
        return {blob, {}, {}};
    }
    Encoded out{blob, std::vector<Texel>(kCoverTexels + blob.texels), {}};
    const std::span<Texel> shape = std::span(out.texels).subspan(kCoverTexels);
    std::memcpy(shape.data(), data, shape.size_bytes());
    const std::array<Texel, kCoverTexels> cover = pack(cover_of(shape));
    std::copy(cover.begin(), cover.end(), out.texels.begin());
    hb_gpu_draw_recycle_blob(draw, encoded);
    return out;
}

Encoded encode_outline(hb_gpu_draw_t* draw, std::span<const Vec2> points) {
    Vec2 lo{INFINITY, INFINITY}, hi{-INFINITY, -INFINITY};
    for (const Vec2& p : points) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
    }
    float half = std::max(hi.x - lo.x, hi.y - lo.y) / 2;
    Blob blob;
    blob.origin = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2};
    blob.scale = half > 0 && std::isfinite(half) ? kShapeHalf / half : 0;
    if (!draw) return {blob, {}, kNoEncoder};
    hb_gpu_draw_set_scale(draw, kShapeEm, kShapeEm);
    if (points.size() >= 3 && blob.scale > 0) {
        hb_draw_funcs_t* funcs = hb_gpu_draw_get_funcs(draw);
        hb_draw_state_t st = HB_DRAW_STATE_DEFAULT;
        auto at = [&](Vec2 p) { return Vec2{(p.x - blob.origin.x) * blob.scale, (p.y - blob.origin.y) * blob.scale}; };
        Vec2 first = at(points[0]);
        hb_draw_move_to(funcs, draw, &st, first.x, first.y);
        for (size_t i = 1; i < points.size(); ++i) {
            Vec2 p = at(points[i]);
            hb_draw_line_to(funcs, draw, &st, p.x, p.y);
        }
        hb_draw_close_path(funcs, draw, &st);
    }
    return encode(draw, blob);
}

} // namespace

struct Atlas::Impl {
    struct Entry {
        Blob blob;
        uint32_t holders = 0;
        uint64_t idle_since = 0;
    };
    // Each entry stays where it is, as what a lookup finds is kept.
    SteadyMap<AtlasKey, std::unique_ptr<Entry>, AtlasKeyHash> entries;
    std::unordered_map<Hash128, std::unique_ptr<Font>, Hash128Hash> fonts;
    Ranges ranges;
    // How many texels have room, how many are in use, and whether an outline has found none since some were given back.
    uint64_t room = std::numeric_limits<uint32_t>::max(), used = 0;
    bool crowded = false, ordinary_refused = false;
    uint64_t turned_away = 0, reserved = 0, revision = 1;
    std::vector<Written> written;
    // Which blobs nothing held at a rendering and since when, the longest first; some are held again by now.
    std::deque<std::pair<AtlasKey, uint64_t>> idle;
    uint64_t rendering = 0;
    hb_gpu_draw_t* draw = hb_gpu_draw_create_or_fail();
    // The outline that is encoded beside the steps for an entity, once it is.
    struct Beside {
        AtlasKey key;
        std::shared_ptr<Encoded> made;
    };
    std::unordered_map<uint64_t, Beside> beside;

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

    // Texels on their way to the device, in one piece with the last that were written when they follow those.
    void write(uint32_t at, std::vector<Texel> texels) {
        if (written.empty() || written.back().at + written.back().texels.size() != at) written.push_back({at, std::move(texels)});
        else written.back().texels.insert(written.back().texels.end(), texels.begin(), texels.end());
    }

    void let_go(const AtlasKey& k, Entry& e) {
        e.idle_since = rendering;
        idle.push_back({k, rendering});
    }

    uint64_t room_for(bool at_once) const { return at_once ? room : room - room / kKept; }
    bool full() const { return crowded || used > room_for(false); }

    Entry* entry(const AtlasKey& k) {
        const auto known = entries.find(k);
        return known ? known->get() : nullptr;
    }

    Lookup store(const AtlasKey& k, Encoded made, bool at_once) {
        if (!made.refused.empty()) return {Found::Refused, nullptr, k, made.refused};
        if (!made.texels.empty()) {
            const uint32_t size = uint32_t(made.texels.size()), first = ranges.take(size);
            if (uint64_t(first) + size > room_for(at_once)) {
                ranges.give(first, size);
                if (!crowded) ++revision;
                crowded = true;
                ordinary_refused |= !at_once;
                ++turned_away;
                return {Found::Waiting, nullptr, k, "there is no room for it"};
            }
            used += size;
            ++revision;
            if (at_once && used > room_for(false)) ++reserved;
            made.blob.at = first + kCoverTexels;
            write(first, std::move(made.texels));
        }
        Entry& e = *entries.try_emplace(k, std::make_unique<Entry>()).first->get();
        e.blob = made.blob;
        let_go(k, e);
        return found(k, e);
    }

    Lookup found(const AtlasKey& k, const Entry& e) const { return {e.blob.texels ? Found::Ready : Found::Empty, &e.blob, k, {}}; }
};

Atlas::Atlas() : impl_(std::make_shared<Impl>()) {}
Atlas::~Atlas() = default;

Lookup Atlas::glyph(World& w, Hash128 font, float weight, uint32_t glyph) {
    AtlasKey k{font, glyph_detail(weight, glyph)};
    if (const Impl::Entry* e = impl_->entry(k)) return impl_->found(k, *e);
    Font* f = impl_->font(w, font);
    if (!f) return {Found::Waiting, nullptr, k, "the font is not here yet"};
    if (!impl_->draw) return {Found::Refused, nullptr, k, kNoEncoder};
    Blob blob;
    blob.scale = float(hb_face_get_upem(f->face));
    // A glyph without an outline draws nothing, as one with an empty outline does.
    if (!hb_gpu_draw_glyph_or_fail(impl_->draw, f->at(weight), glyph)) hb_gpu_draw_clear(impl_->draw);
    return impl_->store(k, encode(impl_->draw, blob), true);
}

Lookup Atlas::outline(Hash128 version, std::span<const Vec2> points, bool at_once) {
    AtlasKey k{version, 0};
    if (const Impl::Entry* e = impl_->entry(k)) return impl_->found(k, *e);
    return impl_->store(k, encode_outline(impl_->draw, points), at_once);
}

Lookup Atlas::outline_beside(Loader& loader, Hash128 version, std::vector<Vec2> points, Id entity) {
    const AtlasKey k{version, 0};
    if (const Impl::Entry* e = impl_->entry(k)) return impl_->found(k, *e);
    const Lookup waits{Found::Waiting, nullptr, k, "its outline is being encoded"};
    if (const auto known = impl_->beside.find(entity.v); known != impl_->beside.end()) {
        if (known->second.key != k) return outline(version, points, false);
        const std::shared_ptr<Encoded> made = known->second.made;
        if (!made) return waits;
        impl_->beside.erase(known);
        return impl_->store(k, std::move(*made), false);
    }
    impl_->beside.emplace(entity.v, Impl::Beside{k, nullptr});
    auto work = [this, k, entity, points = std::move(points), atlas = std::weak_ptr(impl_)] {
        thread_local const std::unique_ptr<hb_gpu_draw_t, decltype(&hb_gpu_draw_destroy)> draw(hb_gpu_draw_create_or_fail(), hb_gpu_draw_destroy);
        const auto made = std::make_shared<Encoded>();
        const auto run = [&] {
            *made = encode_outline(draw.get(), points);
            return true;
        };
        Loader::worked(run, made->refused);
        const auto finish = [this, k, entity, atlas, made](World&) {
            const std::shared_ptr<Impl> here = atlas.lock();
            if (!here) return;
            const auto waits = here->beside.find(entity.v);
            if (waits == here->beside.end() || waits->second.key != k) return;
            waits->second.made = made;
            encoded(entity);
        };
        return Loader::Done{finish, made->texels.size() * sizeof(Texel)};
    };
    // Another atlas may have the same encoded, and another entity.
    const uint64_t whose = uint64_t(reinterpret_cast<uintptr_t>(impl_.get())) ^ (entity.v << 32 | entity.v >> 32);
    loader.encode({version.hi ^ whose, version.lo}, entity, std::move(work));
    return waits;
}

void Atlas::forget_beside(Id entity) { impl_->beside.erase(entity.v); }

void Atlas::hold(const AtlasKey& k) {
    if (Impl::Entry* e = impl_->entry(k)) ++e->holders;
}

void Atlas::release(const AtlasKey& k) {
    Impl::Entry* e = impl_->entry(k);
    if (!e || e->holders == 0) return;
    if (--e->holders == 0) impl_->let_go(k, *e);
}

void Atlas::sweep(uint64_t rendering) {
    impl_->rendering = rendering;
    for (; !impl_->idle.empty() && (rendering - impl_->idle.front().second > kKeepRenderings || impl_->full()); impl_->idle.pop_front()) {
        const auto [key, since] = impl_->idle.front();
        const Impl::Entry* e = impl_->entry(key);
        if (!e || e->holders || e->idle_since != since) continue;
        if (const Blob& b = e->blob; b.texels) {
            impl_->ranges.give(b.at - kCoverTexels, kCoverTexels + b.texels);
            impl_->used -= kCoverTexels + b.texels;
            ++impl_->revision;
            impl_->crowded = false;
        }
        impl_->entries.erase(key);
    }
}

void Atlas::at_most(uint64_t bytes) { impl_->room = bytes / 4 * 3 / sizeof(Texel); ++impl_->revision; }

uint64_t Atlas::last_buffer() const { return impl_->room == std::numeric_limits<uint32_t>::max() ? 0 : impl_->room * sizeof(Texel); }

bool Atlas::full() const { return impl_->full(); }

bool Atlas::nearly_full() const { return impl_->used + impl_->room / kNearlyFull > impl_->room; }

bool Atlas::half_full() const { return impl_->used * 3 >= impl_->room * 2; }

bool Atlas::ordinary_full() const { return impl_->ordinary_refused || impl_->used > impl_->room_for(false); }

bool Atlas::pressure() const { return impl_->used + impl_->room / 8 > impl_->room; }

bool Atlas::reserve_used() const { return impl_->used > impl_->room_for(false); }

uint64_t Atlas::reserve_events() const { return impl_->reserved; }

uint64_t Atlas::room_revision() const { return impl_->revision; }

uint64_t Atlas::turned_away() const { return impl_->turned_away; }

bool Atlas::takes_more() const {
    const uint64_t coming = impl_->beside.size(), each = impl_->used / std::max<size_t>(impl_->entries.size(), 1);
    return !impl_->full() && coming < kMostBeside && impl_->used + coming * each <= impl_->room_for(false);
}

uint32_t Atlas::end() const { return impl_->ranges.end(); }

std::vector<Written> Atlas::take_written() { return std::exchange(impl_->written, {}); }

} // namespace dv::render
