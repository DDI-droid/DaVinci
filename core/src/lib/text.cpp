#include "davinci/lib/text.hpp"

#include <hb.h>

#include "davinci/payloads.hpp"

#include <map>
#include <memory>
#include <mutex>

namespace dv::text {

namespace {

// HarfBuzz objects per font payload, one shaping font per weight, kept for the life of the process.
struct Font {
    std::vector<std::byte> data;
    hb_blob_t* blob = nullptr;
    hb_face_t* face = nullptr;
    std::map<float, hb_font_t*> by_weight;
    unsigned upem = 1000;
    ~Font() {
        for (auto& [weight, font] : by_weight) hb_font_destroy(font);
        if (face) hb_face_destroy(face);
        if (blob) hb_blob_destroy(blob);
    }
};

std::mutex g_fonts_mu;
std::map<std::pair<uint64_t, uint64_t>, std::unique_ptr<Font>> g_fonts;

hb_font_t* at_weight(Font& f, float weight) {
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

Font* font_for(Payloads& p, Hash128 h) {
    std::lock_guard<std::mutex> g(g_fonts_mu);
    auto key = std::make_pair(h.lo, h.hi);
    auto it = g_fonts.find(key);
    if (it != g_fonts.end()) return it->second.get();
    const auto* data = p.fetch(h);
    if (!data || data->empty()) return nullptr;
    auto f = std::make_unique<Font>();
    f->data = *data;
    f->blob = hb_blob_create(reinterpret_cast<const char*>(f->data.data()), unsigned(f->data.size()), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    f->face = hb_face_create(f->blob, 0);
    f->upem = hb_face_get_upem(f->face);
    Font* out = f.get();
    g_fonts.emplace(key, std::move(f));
    return out;
}

} // namespace

void register_types(World& w) { w.component<Text>(Storage::Table); }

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

// Paragraphs split at newlines; lines wrap greedily after spaces once they pass max_width.
bool layout(World& w, Id id) {
    std::optional<Text> t = w.read<Text>(id);
    if (!t) return false;
    Font* f = font_for(w.payloads(), t->font);
    std::string str = get_text(w, id);
    if (!f || (t->nbytes && str.empty())) return false;
    const float scale = t->style.size / float(f->upem);
    hb_font_t* font = at_weight(*f, t->style.weight);
    hb_font_extents_t ext{};
    hb_font_get_h_extents(font, &ext);
    const float ascent = float(ext.ascender) * scale;
    const float line_h = float(ext.ascender - ext.descender + ext.line_gap) * scale * t->style.line_spacing;
    std::vector<Glyph> out;
    float width = 0;
    int line = 0;
    hb_buffer_t* buf = hb_buffer_create();
    auto finish_line = [&](size_t from, float line_w) {
        float shift = 0;
        float box = t->style.max_width > 0 ? t->style.max_width : 0;
        if (t->style.align == Align::Center) shift = (box - line_w) / 2;
        else if (t->style.align == Align::Right) shift = box - line_w;
        if (box > 0 && shift != 0)
            for (size_t i = from; i < out.size(); ++i) out[i].x += shift;
        width = std::max(width, line_w);
        ++line;
    };
    size_t start = 0;
    while (start <= str.size()) {
        size_t nl = str.find('\n', start);
        size_t end = nl == std::string::npos ? str.size() : nl;
        hb_buffer_reset(buf);
        hb_buffer_add_utf8(buf, str.data(), int(str.size()), unsigned(start), int(end - start));
        hb_buffer_guess_segment_properties(buf);
        hb_shape(font, buf, nullptr, 0);
        unsigned n = 0;
        hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &n);
        hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &n);
        size_t line_start = out.size();
        float x = 0, break_x = 0;
        size_t break_at = 0;
        for (unsigned i = 0; i < n; ++i) {
            float adv = float(pos[i].x_advance) * scale;
            bool space = info[i].cluster < str.size() && (str[info[i].cluster] == ' ' || str[info[i].cluster] == '\t');
            if (t->style.max_width > 0 && !space && x + adv > t->style.max_width && break_at > line_start) {
                float moved = break_x;
                std::vector<Glyph> rest(out.begin() + long(break_at), out.end());
                out.resize(break_at);
                finish_line(line_start, moved);
                line_start = out.size();
                float base = ascent + float(line) * line_h;
                float first = rest.empty() ? 0 : rest.front().x;
                for (Glyph g : rest) {
                    g.x -= first;
                    g.y = base;
                    out.push_back(g);
                }
                x -= first;
                break_at = line_start;
                break_x = 0;
            }
            float base = ascent + float(line) * line_h;
            out.push_back({info[i].codepoint, x + float(pos[i].x_offset) * scale, base - float(pos[i].y_offset) * scale, info[i].cluster});
            x += adv;
            if (space) {
                break_at = out.size();
                break_x = x - adv;
            }
        }
        finish_line(line_start, x);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    hb_buffer_destroy(buf);
    t->layout = w.payloads().put(out.data(), out.size() * sizeof(Glyph), w.step_number());
    t->nglyphs = uint32_t(out.size());
    t->extent = {t->style.max_width > 0 ? t->style.max_width : width, float(line) * line_h};
    t->laid_out = t->version;
    w.set(id, *t);
    return true;
}

bool bounds(World& w, Id id, Bounds& out) {
    const Text* t = w.get<Text>(id);
    if (!t) return false;
    out = Bounds{{0, 0, 0}, {t->extent.x, t->extent.y, 0}};
    return true;
}

std::vector<Glyph> glyphs(World& w, Id id) {
    const Text* t = w.get<Text>(id);
    std::vector<Glyph> out;
    if (!t) return out;
    const auto* data = w.payloads().fetch(t->layout);
    if (!data) return out;
    out.resize(data->size() / sizeof(Glyph));
    std::memcpy(out.data(), data->data(), out.size() * sizeof(Glyph));
    return out;
}

} // namespace dv::text
