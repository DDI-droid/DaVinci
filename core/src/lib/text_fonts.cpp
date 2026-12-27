#include "text_fonts.hpp"

#include <algorithm>
#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "davinci/lib/text.hpp"

namespace dv::text {

namespace {

// A face kept for shaping and its fonts at the weights used most recently, first; it holds a reference to each.
struct Face {
    hb_face_t* face = nullptr;
    FaceInfo info{};
    size_t bytes = 0;
    std::vector<std::pair<float, hb_font_t*>> weights;
    std::list<Hash128>::iterator used;
    Face() = default;
    Face(const Face&) = delete;
    Face& operator=(const Face&) = delete;
    ~Face() {
        for (auto& [weight, font] : weights) hb_font_destroy(font);
        if (face) hb_face_destroy(face);
    }
};

struct Cache {
    std::mutex mu;
    // Most recently used first.
    std::list<Hash128> order;
    std::unordered_map<Hash128, std::unique_ptr<Face>, Hash128Hash> faces;
    size_t bytes = 0, budget = kFontCacheBytes;
};

Cache& cache() {
    static Cache c;
    return c;
}

// The blob owns its copy of the bytes, so fonts users still hold outlive the face leaving the cache.
hb_face_t* make_face(std::span<const std::byte> data) {
    auto* copy = new std::vector<std::byte>(data.begin(), data.end());
    hb_blob_t* blob = hb_blob_create(reinterpret_cast<const char*>(copy->data()), unsigned(copy->size()), HB_MEMORY_MODE_READONLY, copy,
                                     [](void* bytes) { delete static_cast<std::vector<std::byte>*>(bytes); });
    hb_face_t* face = hb_face_create(blob, 0);
    hb_blob_destroy(blob);
    return face;
}

// The least recently used faces go while the cache holds more than its budget; the one used last always stays.
void trim(Cache& c) {
    while (c.bytes > c.budget && c.order.size() > 1) {
        auto it = c.faces.find(c.order.back());
        c.bytes -= it->second->bytes;
        c.faces.erase(it);
        c.order.pop_back();
    }
}

// Called with the cache locked.
Face* use(Cache& c, Payloads& p, Hash128 h) {
    if (auto it = c.faces.find(h); it != c.faces.end()) {
        c.order.splice(c.order.begin(), c.order, it->second->used);
        return it->second.get();
    }
    const auto* data = p.fetch(h);
    if (!data || data->empty()) return nullptr;
    auto f = std::make_unique<Face>();
    f->face = make_face(*data);
    f->info = {hb_face_get_upem(f->face), hb_face_get_glyph_count(f->face)};
    f->bytes = data->size();
    c.order.push_front(h);
    f->used = c.order.begin();
    c.bytes += f->bytes;
    Face* out = f.get();
    c.faces.emplace(h, std::move(f));
    trim(c);
    return out;
}

// The face's font at a weight, most recent first; past kFontWeightsKept the least recent goes.
hb_font_t* at_weight(Face& f, float weight) {
    auto it = std::find_if(f.weights.begin(), f.weights.end(), [&](const auto& w) { return w.first == weight; });
    if (it != f.weights.end()) {
        std::rotate(f.weights.begin(), it, it + 1);
        return f.weights.front().second;
    }
    hb_font_t* font = hb_font_create(f.face);
    hb_font_set_scale(font, int(f.info.upem), int(f.info.upem));
    if (weight > 0) {
        const hb_variation_t v{HB_TAG('w', 'g', 'h', 't'), weight};
        hb_font_set_variations(font, &v, 1);
    }
    f.weights.insert(f.weights.begin(), {weight, font});
    if (f.weights.size() > kFontWeightsKept) {
        hb_font_destroy(f.weights.back().second);
        f.weights.pop_back();
    }
    return font;
}

} // namespace

std::optional<FaceInfo> face_info(Payloads& p, Hash128 font) {
    Cache& c = cache();
    std::lock_guard<std::mutex> g(c.mu);
    const Face* f = use(c, p, font);
    return f ? std::optional<FaceInfo>(f->info) : std::nullopt;
}

std::optional<Shaping> shaping_font(Payloads& p, Hash128 font, float weight) {
    Cache& c = cache();
    std::lock_guard<std::mutex> g(c.mu);
    Face* f = use(c, p, font);
    if (!f) return std::nullopt;
    return Shaping{HbFont(hb_font_reference(at_weight(*f, weight))), f->info};
}

void set_font_cache_bytes(size_t bytes) {
    Cache& c = cache();
    std::lock_guard<std::mutex> g(c.mu);
    c.budget = bytes;
    trim(c);
}

FontCacheUse font_cache_use() {
    Cache& c = cache();
    std::lock_guard<std::mutex> g(c.mu);
    FontCacheUse u{c.bytes, c.faces.size(), 0};
    for (const auto& [h, f] : c.faces) u.weights += f->weights.size();
    return u;
}

} // namespace dv::text
