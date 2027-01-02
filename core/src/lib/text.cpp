#include "davinci/lib/text.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/tree_systems.hpp"

#include "davinci/payloads.hpp"
#include "text_fonts.hpp"
#include "text_layout.hpp"
#include "text_payload.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_set>
#include <utility>

namespace dv::text {

namespace {

// The text's stored layout, when this build reads it and it makes sense; a payload or font not here reads as none.
bool read(World& w, const Text& t, GlyphRuns& out) {
    const auto* data = w.payloads().fetch(t.layout);
    Expected e;
    e.layout_version = t.layout_version;
    e.nbytes = t.nbytes;
    e.glyphs_in = [&w](Hash128 font) -> std::optional<uint32_t> {
        const std::optional<FaceInfo> f = face_info(w.payloads(), font);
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

void note_all(World& w, Pending& pending) {
    w.query<const Text>().each([&](Id id, const Text&) { pending.insert(id.v); });
}

// The pending texts of this world's own tree that need it are laid out; one whose layout, words or font aren't here yet is reached once they are.
void lay_out_pending(World& w, Pending& pending) {
    for (uint64_t v : std::exchange(pending, {})) {
        const Id id(v);
        if (!w.has<Text>(id) || !machines::in_own_tree(w, id)) continue;
        Payloads::For look(w.payloads(), id);
        if (needs_layout(w, id) && !look.reading()) layout(w, id);
    }
}

} // namespace

void register_types(World& w) { w.component<Text>(Storage::Table); }

bool set_language(Style& s, std::string_view bcp47) {
    if (bcp47.size() >= kLanguageBytes) return false;
    std::memset(s.language, 0, sizeof(s.language));
    std::memcpy(s.language, bcp47.data(), bcp47.size());
    return true;
}

bool install(World& w) {
    if (w.in_library("dv.text.layout")) return false;
    auto pending = std::make_shared<Pending>();
    note_all(w, *pending);
    w.system("dv.text.layout", [pending](World& w) {
        note_changes(w, w.step_changes(), w.step_ops(), *pending);
        lay_out_pending(w, *pending);
    });
    library_system(w, "dv.text.changed", [pending, missed = MissedSteps(w)](World& w) mutable {
        if (missed(w)) note_all(w, *pending);
        note_changes(w, w.step_changes(), w.step_ops(), *pending);
        for (Id id : w.payloads().reached()) pending->insert(id.v);
    });
    return true;
}

Hash128 add_font(World& w, const void* data, size_t n) { return w.payloads().put(data, n, w.step_number()); }

Id create(World& w, std::string_view utf8, Hash128 font, const Style& style, const Placement& at, Id parent) {
    Text t;
    t.utf8 = w.payloads().put(utf8.data(), utf8.size(), w.step_number());
    t.nbytes = uint32_t(utf8.size());
    t.font = font;
    t.style = style;
    t.version = 1;
    const Id id = w.create(parent, at, t);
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

// By their hash, so the words needn't be here.
bool set_if_unchanged(World& w, Id id, std::string_view before, std::string_view after) {
    const Text* t = w.get<Text>(id);
    if (!t || !(t->utf8 ? t->utf8 == content_hash(before.data(), before.size()) : before.empty())) return false;
    set_text(w, id, after);
    return true;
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
    const Style style = usable(t->style);
    const std::optional<Shaping> f = shaping_font(w.payloads(), t->font, style.weight);
    std::string str = get_text(w, id);
    if (!f || (t->nbytes && str.empty())) return false;
    const ShapingFont font{f->font.get(), t->font, f->info.upem};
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
