#include "davinci/lib/text.hpp"

#include <hb.h>

#include "davinci/payloads.hpp"
#include "text_layout.hpp"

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
    unsigned upem = 1000;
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
    Loaded* out = f.get();
    g_fonts.emplace(key, std::move(f));
    return out;
}

// The layout payload: this header, then its fonts, lines, runs and glyphs.
struct Header {
    uint32_t format, nfonts, nlines, nruns, nglyphs;
};
constexpr uint32_t kFormat = 1;

// Entries are stored field by field with no padding, so equal layouts are equal bytes.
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

std::vector<std::byte> pack(const GlyphRuns& g) {
    std::vector<std::byte> out;
    put(out, Header{kFormat, uint32_t(g.fonts.size()), uint32_t(g.lines.size()), uint32_t(g.runs.size()), uint32_t(g.glyphs.size())});
    put_all(out, g.fonts);
    put_all(out, g.lines);
    put_all(out, g.runs);
    put_all(out, g.glyphs);
    return out;
}

// Every line's runs, every run's glyphs and every glyph's font lie inside the payload; it may come from a peer.
bool consistent(const GlyphRuns& g) {
    for (const Line& l : g.lines)
        if (uint64_t(l.first) + l.count > g.runs.size()) return false;
    for (const Run& r : g.runs)
        if (uint64_t(r.first) + r.count > g.glyphs.size()) return false;
    for (const Glyph& gl : g.glyphs)
        if (gl.font >= g.fonts.size()) return false;
    return true;
}

bool unpack(std::span<const std::byte> in, GlyphRuns& g) {
    if (in.size() < sizeof(Header)) return false;
    const std::byte* p = in.data();
    const Header h = get<Header>(p);
    const uint64_t size = sizeof(Header) + uint64_t(h.nfonts) * kBytes<Font> + uint64_t(h.nlines) * kBytes<Line> +
                          uint64_t(h.nruns) * kBytes<Run> + uint64_t(h.nglyphs) * kBytes<Glyph>;
    if (h.format != kFormat || in.size() != size) return false;
    get_all(p, g.fonts, h.nfonts);
    get_all(p, g.lines, h.nlines);
    get_all(p, g.runs, h.nruns);
    get_all(p, g.glyphs, h.nglyphs);
    return consistent(g);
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
    for (uint64_t v : pending) {
        const Text* t = w.get<Text>(Id(v));
        if (t && needs_layout(*t) && authority_of(w, Id(v)).device == w.device()) due.push_back(Id(v));
    }
    pending.clear();
    for (Id id : due)
        if (!layout(w, id)) pending.insert(id.v);
}

} // namespace

void register_types(World& w) { w.component<Text>(Storage::Table); }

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
    const ShapingFont font{at_weight(*f, t->style.weight), t->font, f->upem};
    const std::vector<std::byte> bytes = pack(lay_out(str, font, t->style, t->extent));
    t->layout = w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    t->laid_out = t->version;
    t->layout_version = kLayoutVersion;
    w.set(id, *t);
    return true;
}

bool needs_layout(const Text& t) { return t.laid_out != t.version || t.layout_version < kOldestReadableLayout; }

bool bounds(World& w, Id id, Bounds& out) {
    const Text* t = w.get<Text>(id);
    if (!t) return false;
    out = Bounds{{0, 0, 0}, {t->extent.x, t->extent.y, 0}};
    return true;
}

GlyphRuns glyph_runs(World& w, Id id) {
    const Text* t = w.get<Text>(id);
    GlyphRuns out;
    if (!t) return out;
    const auto* data = w.payloads().fetch(t->layout);
    if (!data || !unpack(*data, out)) return {};
    return out;
}

} // namespace dv::text
