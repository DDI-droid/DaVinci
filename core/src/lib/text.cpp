#include "davinci/lib/text.hpp"

#include <hb.h>

#include "davinci/payloads.hpp"
#include "text_layout.hpp"
#include "text_payload.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_set>

namespace dv::text {

namespace {

// HarfBuzz objects per font payload, one shaping font per weight, kept for the life of the process.
struct Loaded {
    std::vector<std::byte> data;
    hb_blob_t* blob = nullptr;
    hb_face_t* face = nullptr;
    std::map<float, hb_font_t*> by_weight;
    unsigned upem = kDefaultUpem;
    uint32_t glyphs = 0;
    ~Loaded() {
        for (auto& [weight, font] : by_weight) hb_font_destroy(font);
        if (face) hb_face_destroy(face);
        if (blob) hb_blob_destroy(blob);
    }
};

std::mutex g_fonts_mu;
std::map<std::pair<uint64_t, uint64_t>, std::unique_ptr<Loaded>> g_fonts;

hb_font_t* at_weight(Loaded& f, float weight) {
    std::lock_guard<std::mutex> g(g_fonts_mu);
    auto it = f.by_weight.find(weight);
    if (it != f.by_weight.end()) return it->second;
    hb_font_t* font = hb_font_create(f.face);
    hb_font_set_scale(font, int(f.upem), int(f.upem));
    if (weight > 0) {
        hb_variation_t v{HB_TAG('w', 'g', 'h', 't'), weight};
        hb_font_set_variations(font, &v, 1);
    }
    f.by_weight.emplace(weight, font);
    return font;
}

Loaded* font_for(Payloads& p, Hash128 h) {
    std::lock_guard<std::mutex> g(g_fonts_mu);
    auto key = std::make_pair(h.lo, h.hi);
    auto it = g_fonts.find(key);
    if (it != g_fonts.end()) return it->second.get();
    const auto* data = p.fetch(h);
    if (!data || data->empty()) return nullptr;
    auto f = std::make_unique<Loaded>();
    f->data = *data;
    f->blob = hb_blob_create(reinterpret_cast<const char*>(f->data.data()), unsigned(f->data.size()), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    f->face = hb_face_create(f->blob, 0);
    f->upem = hb_face_get_upem(f->face);
    f->glyphs = hb_face_get_glyph_count(f->face);
    Loaded* out = f.get();
    g_fonts.emplace(key, std::move(f));
    return out;
}

// The text's stored layout, when this build reads it and it makes sense; a payload or font not here reads as none.
bool read(World& w, const Text& t, GlyphRuns& out) {
    const auto* data = w.payloads().fetch(t.layout);
    Expected e;
    e.layout_version = t.layout_version;
    e.nbytes = t.nbytes;
    e.glyphs_in = [&w](Hash128 font) -> std::optional<uint32_t> {
        const Loaded* f = font_for(w.payloads(), font);
        return f ? std::optional<uint32_t>(f->glyphs) : std::nullopt;
    };
    return data && decode(*data, e, out);
}

// A style the engine can lay out: sizes finite and in range, the rest finite.
Style usable(Style s) {
    const Style defaults;
    s.size = std::isfinite(s.size) && s.size > 0 ? std::min(s.size, kMaxSize) : defaults.size;
    s.max_width = std::isfinite(s.max_width) && s.max_width > 0 ? s.max_width : 0;
    if (!std::isfinite(s.line_spacing)) s.line_spacing = defaults.line_spacing;
    if (!std::isfinite(s.weight)) s.weight = defaults.weight;
    return s;
}

// Texts changed since they were last looked at; a loaded board's are all looked at once.
using Pending = std::unordered_set<uint64_t>;

void note_changes(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops, Pending& pending) {
    const TypeId t = w.type<Text>();
    const Store& s = w.store();
    for (const Change& c : changes)
        if (c.type == t) pending.insert(c.id.v);
    for (const LoggedOp& o : ops)
        if ((o.op.op == Op::Add && o.op.type == t) || (o.op.op == Op::Create && o.op.type < s.tables.n && s.table_has(o.op.type, t)))
            pending.insert(o.op.id.v);
}

// The pending texts this device owns that need it are laid out; one whose font is not here yet waits.
void lay_out_pending(World& w, Pending& pending) {
    std::vector<Id> due;
    for (uint64_t v : pending)
        if (w.has<Text>(Id(v)) && authority_of(w, Id(v)).device == w.device() && needs_layout(w, Id(v))) due.push_back(Id(v));
    pending.clear();
    for (Id id : due)
        if (!layout(w, id)) pending.insert(id.v);
}

} // namespace

void register_types(World& w) { w.component<Text>(Storage::Table); }

bool set_language(Style& s, std::string_view bcp47) {
    if (bcp47.size() >= kLanguageBytes) return false;
    std::memset(s.language, 0, sizeof(s.language));
    std::memcpy(s.language, bcp47.data(), bcp47.size());
    return true;
}

uint64_t install(World& w) {
    if (w.has_system("dv.text.layout")) return 0;
    auto pending = std::make_shared<Pending>();
    w.query<const Text>().each([&](Id id, const Text&) { pending->insert(id.v); });
    w.system("dv.text.layout", [pending](World& w) {
        note_changes(w, w.step_changes(), w.step_ops(), *pending);
        lay_out_pending(w, *pending);
    });
    return w.on_publish([pending](World& w, std::span<const Change> c, std::span<const LoggedOp> o) { note_changes(w, c, o, *pending); });
}

Hash128 add_font(World& w, const void* data, size_t n) { return w.payloads().put(data, n, w.step_number()); }

Id create(World& w, std::string_view utf8, Hash128 font, const Style& style, const Placement& at, Id parent) {
    Id id = w.create(parent);
    w.set(id, at);
    Text t;
    t.utf8 = w.payloads().put(utf8.data(), utf8.size(), w.step_number());
    t.nbytes = uint32_t(utf8.size());
    t.font = font;
    t.style = style;
    t.version = 1;
    w.set(id, t);
    layout(w, id);
    return id;
}

void set_text(World& w, Id id, std::string_view utf8) {
    std::optional<Text> t = w.read<Text>(id);
    if (!t) return;
    t->utf8 = w.payloads().put(utf8.data(), utf8.size(), w.step_number());
    t->nbytes = uint32_t(utf8.size());
    t->version += 1;
    w.set(id, *t);
}

void set_style(World& w, Id id, const Style& style) {
    std::optional<Text> t = w.read<Text>(id);
    if (!t) return;
    t->style = style;
    t->version += 1;
    w.set(id, *t);
}

std::string get_text(World& w, Id id) {
    const Text* t = w.get<Text>(id);
    if (!t) return {};
    const auto* data = w.payloads().fetch(t->utf8);
    return data ? std::string(reinterpret_cast<const char*>(data->data()), data->size()) : std::string{};
}

bool layout(World& w, Id id) {
    std::optional<Text> t = w.read<Text>(id);
    if (!t) return false;
    Loaded* f = font_for(w.payloads(), t->font);
    std::string str = get_text(w, id);
    if (!f || (t->nbytes && str.empty())) return false;
    const Style style = usable(t->style);
    const ShapingFont font{at_weight(*f, style.weight), t->font, f->upem};
    const std::vector<std::byte> bytes = encode(lay_out(str, font, style, t->extent));
    t->layout = w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    t->nbytes = uint32_t(str.size());
    t->laid_out = t->version;
    t->layout_version = kLayoutVersion;
    w.set(id, *t);
    return true;
}

bool needs_layout(World& w, Id id) {
    const Text* t = w.get<Text>(id);
    GlyphRuns unused;
    return t && (t->laid_out != t->version || !read(w, *t, unused));
}

bool bounds(World& w, Id id, Bounds& out) {
    const Text* t = w.get<Text>(id);
    if (!t) return false;
    out = Bounds{{0, 0, 0}, {t->extent.x, t->extent.y, 0}};
    return true;
}

GlyphRuns glyph_runs(World& w, Id id) {
    const Text* t = w.get<Text>(id);
    GlyphRuns out;
    if (!t || !read(w, *t, out)) return {};
    return out;
}

} // namespace dv::text
