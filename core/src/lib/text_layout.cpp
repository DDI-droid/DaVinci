#include "text_layout.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <SheenBidi/SheenBidi.h>
#include <linebreak.h>

namespace dv::text {

// The engine's pinned parts: a change to any of them can move glyphs, so it comes with a new kLayoutVersion.
static_assert(HB_VERSION_MAJOR == 15 && HB_VERSION_MINOR == 2 && HB_VERSION_MICRO == 0, "HarfBuzz changed: bump kLayoutVersion");
static_assert(SHEENBIDI_VERSION_MAJOR == 2 && SHEENBIDI_VERSION_MINOR == 9 && SHEENBIDI_VERSION_PATCH == 0, "SheenBidi changed: bump kLayoutVersion");
static_assert(UNIBREAK_VERSION == 0x0800, "libunibreak changed: bump kLayoutVersion");

namespace {

// A shaped glyph in font units.
struct Shaped {
    uint32_t id, cluster;
    int32_t advance, dx, dy;
};

// Bytes [start, end) at one bidi level and script, shaped; glyphs in HarfBuzz's visual order.
struct ShapedRun {
    uint32_t start, end;
    SBLevel level;
    hb_script_t script;
    std::vector<Shaped> glyphs;
};

// What lines break between, in logical order: bytes [start, end) and glyphs [first, first + count) of its run.
struct Cluster {
    uint32_t start, end, run, first, count;
    int64_t advance;
    // Whitespace that hangs past a line's end (UAX #9 L1).
    bool hangs;
    bool may_start = false, must_start = false;
};

// What aligning a line needs, in font units: where its shown part starts and how wide that is.
struct LineExtent {
    int64_t left, width;
    bool rtl;
};

using ClusterRange = std::pair<uint32_t, uint32_t>;

// A letter, which never forces a break: a break before it is forced only by what precedes it.
constexpr utf32_t kAnyLetter = 'a';

// Every glyph comes from the style's font until text falls back between fonts.
constexpr uint32_t kStyleFont = 0;

bool starts_code_point(char c) { return (uint8_t(c) & 0xC0) != 0x80; }
bool is_rtl(SBLevel level) { return level & 1; }

// Each byte's script (UAX #24); Common and Inherited take the script before them, or at the start the first after.
std::vector<SBScript> scripts_of(const SBCodepointSequence& seq, size_t n) {
    std::vector<SBScript> out(n, SBScriptZYYY);
    SBScriptLocatorRef locator = SBScriptLocatorCreate();
    SBScriptLocatorLoadCodepoints(locator, &seq);
    while (SBScriptLocatorMoveNext(locator)) {
        const SBScriptAgent* a = SBScriptLocatorGetAgent(locator);
        std::fill_n(out.begin() + long(a->offset), a->length, a->script);
    }
    SBScriptLocatorRelease(locator);
    auto weak = [](SBScript s) { return s == SBScriptZYYY || s == SBScriptZINH; };
    auto first = std::find_if_not(out.begin(), out.end(), weak);
    if (first != out.end()) std::fill(out.begin(), first, *first);
    for (size_t i = 1; i < n; ++i)
        if (weak(out[i])) out[i] = out[i - 1];
    return out;
}

// The style's language tag, bounded even when a peer sent it unterminated.
std::string_view language_of(const Style& s) { return {s.language, strnlen(s.language, kLanguageBytes)}; }

// The tag libunibreak tailors breaks by; Japanese breaks strictly, as Android does by default.
std::string unibreak_language(std::string_view tag) {
    const bool japanese = tag == "ja" || tag.substr(0, 3) == "ja-";
    return std::string(tag) + (japanese ? "-strict" : "");
}

// UAX #14 per byte, tailored to the language when there is one: whether a line may or must break after it.
std::vector<char> breaks_of(std::string_view s, const std::string& language) {
    std::vector<char> out(s.size());
    if (!s.empty())
        set_linebreaks_utf8(reinterpret_cast<const utf8_t*>(s.data()), s.size(), language.empty() ? nullptr : language.c_str(), out.data());
    return out;
}

// Greedy line filling at UAX #14 opportunities; each word is measured once and trailing whitespace never counts.
class LineFiller {
public:
    LineFiller(const std::vector<Cluster>& clusters, double max) : c_(clusters), max_(max) {}
    std::vector<ClusterRange> fill();

private:
    struct Word {
        uint32_t start, shown, end;
        int64_t width, trail;
    };
    Word word(uint32_t i) const;
    void add(const Word& w);
    void cut(const Word& w);
    void end_line(uint32_t at);

    const std::vector<Cluster>& c_;
    const double max_;
    uint32_t start_ = 0;
    int64_t width_ = 0, hanging_ = 0;
    std::vector<ClusterRange> lines_;
};

float aligned_left(Align a, bool rtl, float box, float width) {
    if (a == Align::Start) a = rtl ? Align::Right : Align::Left;
    else if (a == Align::End) a = rtl ? Align::Left : Align::Right;
    if (a == Align::Center) return (box - width) / 2;
    if (a == Align::Right) return box - width;
    return 0;
}

class Layouter {
public:
    Layouter(std::string_view s, const ShapingFont& font, const Style& style);
    ~Layouter();
    Layouter(const Layouter&) = delete;
    Layouter& operator=(const Layouter&) = delete;
    GlyphRuns run(Vec2& extent);

private:
    SBLevel base_level() const;
    SBLevel following_level(SBLevel resolved) const;
    bool starts_right_to_left() const;
    SBCodepoint code_point(uint32_t at) const;
    uint32_t separator_start(uint32_t start, uint32_t end) const;
    void paragraph(SBParagraphRef p, uint32_t start, uint32_t end);
    bool ends_with_hard_break(uint32_t start, uint32_t end) const;
    void itemize(SBParagraphRef p, uint32_t start, uint32_t end);
    void shape(ShapedRun& r, uint32_t start, uint32_t end);
    void show_controls_as_spaces(ShapedRun& r) const;
    void add_clusters(uint32_t run);
    bool is_control(uint32_t at) const;
    bool hangs(uint32_t at) const;
    void mark_breaks();
    std::vector<ClusterRange> break_lines() const;
    void place_line(SBParagraphRef p, bool rtl, ClusterRange r);
    int64_t place_bidi_run(const SBRun& br, float baseline, int64_t pen);
    int64_t place_piece(const ShapedRun& r, uint32_t lo, uint32_t hi, SBLevel level, float baseline, int64_t pen);
    void empty_line(uint32_t at, bool rtl);
    float next_baseline() const;
    void align(Vec2& extent);

    std::string_view s_;
    const ShapingFont& font_;
    const Style& style_;
    float scale_;
    float ascent_ = 0, line_height_ = 0;
    SBCodepointSequence seq_;
    SBAlgorithmRef bidi_ = nullptr;
    std::vector<SBScript> scripts_;
    std::vector<char> breaks_;
    hb_language_t language_;
    hb_buffer_t* buffer_;
    hb_codepoint_t space_ = 0;
    int32_t space_advance_ = 0;
    std::vector<ShapedRun> runs_;
    std::vector<Cluster> clusters_;
    std::vector<LineExtent> extents_;
    GlyphRuns out_;
};

Layouter::Layouter(std::string_view s, const ShapingFont& font, const Style& style)
    : s_(s), font_(font), style_(style), scale_(style.size / float(font.upem)), seq_{SBStringEncodingUTF8, s.data(), s.size()},
      scripts_(scripts_of(seq_, s.size())), breaks_(breaks_of(s, unibreak_language(language_of(style)))),
      language_(language_of(style).empty() ? HB_LANGUAGE_INVALID : hb_language_from_string(style.language, int(language_of(style).size()))),
      buffer_(hb_buffer_create()) {
    if (!s.empty()) bidi_ = SBAlgorithmCreate(&seq_);
    hb_font_extents_t ext{};
    hb_font_get_h_extents(font.font, &ext);
    ascent_ = float(ext.ascender) * scale_;
    line_height_ = float(ext.ascender - ext.descender + ext.line_gap) * scale_ * style.line_spacing;
    if (hb_font_get_nominal_glyph(font.font, ' ', &space_)) space_advance_ = hb_font_get_glyph_h_advance(font.font, space_);
}

Layouter::~Layouter() {
    hb_buffer_destroy(buffer_);
    if (bidi_) SBAlgorithmRelease(bidi_);
}

GlyphRuns Layouter::run(Vec2& extent) {
    const uint32_t n = uint32_t(s_.size());
    bool open_end = true;
    SBLevel level = base_level();
    for (uint32_t at = 0; at < n;) {
        SBParagraphRef p = SBAlgorithmCreateParagraph(bidi_, at, n - at, level);
        const uint32_t end = at + uint32_t(SBParagraphGetLength(p));
        const uint32_t content = separator_start(at, end);
        level = following_level(SBParagraphGetBaseLevel(p));
        paragraph(p, at, content);
        SBParagraphRelease(p);
        open_end = content != end;
        at = end;
    }
    // Empty text, or a separator at its end, leaves an empty last line.
    if (open_end) empty_line(n, is_rtl(level));
    align(extent);
    out_.fonts = {{font_.id, style_.weight}};
    return std::move(out_);
}

// Auto: a paragraph without strong characters takes the direction of the text's first strong character.
SBLevel Layouter::base_level() const {
    if (style_.direction == Direction::LeftToRight) return 0;
    if (style_.direction == Direction::RightToLeft) return 1;
    return starts_right_to_left() ? SBLevelDefaultRTL : SBLevelDefaultLTR;
}

// Auto: after the first paragraph, one without strong characters takes the direction of the paragraph before it.
SBLevel Layouter::following_level(SBLevel resolved) const {
    if (style_.direction != Direction::Auto) return base_level();
    return is_rtl(resolved) ? SBLevelDefaultRTL : SBLevelDefaultLTR;
}

// UAX #9 P2 over the whole text: its first strong character outside isolates is right to left.
bool Layouter::starts_right_to_left() const {
    int isolates = 0;
    for (SBUInteger at = 0; at < s_.size();) {
        const SBBidiType t = SBCodepointGetBidiType(SBCodepointDecodeNextFromUTF8(reinterpret_cast<const SBUInt8*>(s_.data()), s_.size(), &at));
        if (t == SBBidiTypeLRI || t == SBBidiTypeRLI || t == SBBidiTypeFSI) ++isolates;
        else if (t == SBBidiTypePDI && isolates > 0) --isolates;
        else if (isolates == 0 && (t == SBBidiTypeL || t == SBBidiTypeR || t == SBBidiTypeAL)) return t != SBBidiTypeL;
    }
    return false;
}

SBCodepoint Layouter::code_point(uint32_t at) const {
    SBUInteger i = at;
    return SBCodepointDecodeNextFromUTF8(reinterpret_cast<const SBUInt8*>(s_.data()), s_.size(), &i);
}

// Where the paragraph's separator (bidi class B; CR LF counts as one) starts, or end when it has none.
uint32_t Layouter::separator_start(uint32_t start, uint32_t end) const {
    uint32_t at = end;
    while (at > start) {
        uint32_t cp = at - 1;
        while (cp > start && !starts_code_point(s_[cp])) --cp;
        if (SBCodepointGetBidiType(code_point(cp)) != SBBidiTypeB) break;
        at = cp;
    }
    return at;
}

void Layouter::paragraph(SBParagraphRef p, uint32_t start, uint32_t end) {
    const bool rtl = is_rtl(SBParagraphGetBaseLevel(p));
    if (start == end) return empty_line(start, rtl);
    runs_.clear();
    clusters_.clear();
    itemize(p, start, end);
    for (uint32_t i = 0; i < runs_.size(); ++i) {
        shape(runs_[i], start, end);
        add_clusters(i);
    }
    // HarfBuzz deletes default ignorables when the font has no space glyph, which can leave nothing to place.
    if (clusters_.empty()) return empty_line(start, rtl);
    mark_breaks();
    for (ClusterRange r : break_lines()) place_line(p, rtl, r);
    if (ends_with_hard_break(start, end)) empty_line(end, rtl);
}

// A line separator, form feed or vertical tab at the paragraph's end still starts a line after it (UAX #14 BK).
bool Layouter::ends_with_hard_break(uint32_t start, uint32_t end) const {
    uint32_t last = end - 1;
    while (last > start && !starts_code_point(s_[last])) --last;
    return is_line_breakable(code_point(last), kAnyLetter, nullptr) == LINEBREAK_MUSTBREAK;
}

// Runs of one bidi level and one script, in logical order.
void Layouter::itemize(SBParagraphRef p, uint32_t start, uint32_t end) {
    const SBLevel* levels = SBParagraphGetLevelsPtr(p);
    const uint32_t offset = uint32_t(SBParagraphGetOffset(p));
    auto level = [&](uint32_t at) { return levels[at - offset]; };
    uint32_t from = start;
    for (uint32_t at = start + 1; at <= end; ++at) {
        if (at < end && (!starts_code_point(s_[at]) || (level(at) == level(from) && scripts_[at] == scripts_[from]))) continue;
        runs_.push_back({from, at, level(from), hb_script_from_iso15924_tag(SBScriptGetUnicodeTag(scripts_[from])), {}});
        from = at;
    }
}

// Shaped with the paragraph as context, in the style's language only: HarfBuzz's own default is the process locale.
void Layouter::shape(ShapedRun& r, uint32_t start, uint32_t end) {
    hb_buffer_clear_contents(buffer_);
    hb_buffer_add_utf8(buffer_, s_.data() + start, int(end - start), r.start - start, int(r.end - r.start));
    hb_buffer_set_direction(buffer_, is_rtl(r.level) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_set_script(buffer_, r.script);
    hb_buffer_set_language(buffer_, language_);
    unsigned flags = HB_BUFFER_FLAG_DEFAULT;
    if (r.start == start) flags |= HB_BUFFER_FLAG_BOT;
    if (r.end == end) flags |= HB_BUFFER_FLAG_EOT;
    hb_buffer_set_flags(buffer_, hb_buffer_flags_t(flags));
    hb_shape(font_.font, buffer_, nullptr, 0);
    unsigned n = 0;
    const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buffer_, &n);
    const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buffer_, &n);
    r.glyphs.resize(n);
    for (unsigned i = 0; i < n; ++i)
        r.glyphs[i] = {info[i].codepoint, info[i].cluster + start, pos[i].x_advance, pos[i].x_offset, pos[i].y_offset};
    show_controls_as_spaces(r);
}

// A control's own glyph, the first of its cluster in logical order, shows as a space; marks on it keep theirs.
void Layouter::show_controls_as_spaces(ShapedRun& r) const {
    for (uint32_t i = 0; i < r.glyphs.size();) {
        uint32_t j = i + 1;
        while (j < r.glyphs.size() && r.glyphs[j].cluster == r.glyphs[i].cluster) ++j;
        if (is_control(r.glyphs[i].cluster)) r.glyphs[is_rtl(r.level) ? j - 1 : i] = {space_, r.glyphs[i].cluster, space_advance_, 0, 0};
        i = j;
    }
}

// The run's glyph clusters, appended in logical order.
void Layouter::add_clusters(uint32_t run) {
    const ShapedRun& r = runs_[run];
    const size_t from = clusters_.size();
    for (uint32_t i = 0; i < r.glyphs.size();) {
        uint32_t j = i;
        int64_t advance = 0;
        while (j < r.glyphs.size() && r.glyphs[j].cluster == r.glyphs[i].cluster) advance += r.glyphs[j++].advance;
        clusters_.push_back({r.glyphs[i].cluster, 0, run, i, j - i, advance, hangs(r.glyphs[i].cluster)});
        i = j;
    }
    if (is_rtl(r.level)) std::reverse(clusters_.begin() + long(from), clusters_.end());
    for (size_t k = from; k < clusters_.size(); ++k) clusters_[k].end = k + 1 < clusters_.size() ? clusters_[k + 1].start : r.end;
}

// Controls and line or paragraph separators show as a space.
bool Layouter::is_control(uint32_t at) const {
    const SBGeneralCategory c = SBCodepointGetGeneralCategory(code_point(at));
    return c == SBGeneralCategoryCC || c == SBGeneralCategoryZL || c == SBGeneralCategoryZP;
}

// UAX #9 L1's trailing whitespace: spaces, tabs, isolate and embedding controls, and the boundary neutrals X9 sets aside.
bool Layouter::hangs(uint32_t at) const {
    const SBBidiType t = SBCodepointGetBidiType(code_point(at));
    return t == SBBidiTypeWS || t == SBBidiTypeS || t == SBBidiTypeBN || (t >= SBBidiTypeLRI && t <= SBBidiTypePDF);
}

// Where lines may and must start among the paragraph's clusters (UAX #14); one inside a cluster is skipped.
void Layouter::mark_breaks() {
    for (Cluster& c : clusters_) {
        const char before = c.start > 0 ? breaks_[c.start - 1] : LINEBREAK_NOBREAK;
        c.must_start = before == LINEBREAK_MUSTBREAK;
        c.may_start = c.must_start || before == LINEBREAK_ALLOWBREAK;
    }
}

std::vector<ClusterRange> Layouter::break_lines() const {
    const double max = style_.max_width > 0 ? double(style_.max_width) / double(scale_) : std::numeric_limits<double>::infinity();
    return LineFiller(clusters_, max).fill();
}

std::vector<ClusterRange> LineFiller::fill() {
    const uint32_t n = uint32_t(c_.size());
    for (uint32_t i = 0; i < n;) {
        const Word w = word(i);
        if (w.width > 0 && double(width_ + hanging_ + w.width) > max_) {
            if (i > start_) end_line(i);
            if (double(w.width) > max_) cut(w);
            else add(w);
        } else {
            add(w);
        }
        i = w.end;
        if (i < n && c_[i].must_start) end_line(i);
    }
    lines_.push_back({start_, n});
    return std::move(lines_);
}

// The clusters from i to the next opportunity: the width they show and the whitespace that hangs after it.
LineFiller::Word LineFiller::word(uint32_t i) const {
    Word w{i, i, i + 1, 0, 0};
    while (w.end < c_.size() && !c_[w.end].may_start) ++w.end;
    for (uint32_t k = i; k < w.end; ++k) {
        if (c_[k].hangs) {
            w.trail += c_[k].advance;
            continue;
        }
        w.width += w.trail + c_[k].advance;
        w.trail = 0;
        w.shown = k + 1;
    }
    return w;
}

void LineFiller::add(const Word& w) {
    width_ += hanging_ + w.width;
    hanging_ = w.trail;
}

// A word wider than a line, alone on it: whole lines of its clusters in one pass, the rest left open.
void LineFiller::cut(const Word& w) {
    int64_t piece = 0;
    for (uint32_t k = w.start; k < w.shown; ++k) {
        if (k > start_ && double(piece + c_[k].advance) > max_) {
            end_line(k);
            piece = 0;
        }
        piece += c_[k].advance;
    }
    width_ = piece;
    hanging_ = w.trail;
}

void LineFiller::end_line(uint32_t at) {
    lines_.push_back({start_, at});
    start_ = at;
    width_ = hanging_ = 0;
}

float Layouter::next_baseline() const { return ascent_ + float(out_.lines.size()) * line_height_; }

// One line in visual order (UAX #9 L1, L2), its trailing whitespace at the paragraph's end side.
void Layouter::place_line(SBParagraphRef p, bool rtl, ClusterRange r) {
    const auto [first, last] = r;
    uint32_t shown = last;
    while (shown > first && clusters_[shown - 1].hangs) --shown;
    int64_t width = 0, hanging = 0;
    for (uint32_t k = first; k < shown; ++k) width += clusters_[k].advance;
    for (uint32_t k = shown; k < last; ++k) hanging += clusters_[k].advance;
    Line line{};
    line.baseline = next_baseline();
    line.first = uint32_t(out_.runs.size());
    line.start = clusters_[first].start;
    line.end = clusters_[last - 1].end;
    SBLineRef visual = SBParagraphCreateLine(p, line.start, line.end - line.start);
    const SBRun* runs = SBLineGetRunsPtr(visual);
    int64_t pen = 0;
    for (SBUInteger k = 0; k < SBLineGetRunCount(visual); ++k) pen = place_bidi_run(runs[k], line.baseline, pen);
    SBLineRelease(visual);
    line.count = uint32_t(out_.runs.size()) - line.first;
    out_.lines.push_back(line);
    extents_.push_back({rtl ? hanging : 0, width, rtl});
}

// The shaped runs a bidi run covers, left to right.
int64_t Layouter::place_bidi_run(const SBRun& br, float baseline, int64_t pen) {
    const uint32_t lo = uint32_t(br.offset), hi = uint32_t(br.offset + br.length);
    auto first = std::partition_point(runs_.begin(), runs_.end(), [&](const ShapedRun& r) { return r.end <= lo; });
    auto last = std::partition_point(first, runs_.end(), [&](const ShapedRun& r) { return r.start < hi; });
    auto place = [&](const ShapedRun& r) { pen = place_piece(r, std::max(lo, r.start), std::min(hi, r.end), br.level, baseline, pen); };
    if (is_rtl(br.level)) std::for_each(std::make_reverse_iterator(last), std::make_reverse_iterator(first), place);
    else std::for_each(first, last, place);
    return pen;
}

// The glyphs of r for bytes [lo, hi) as one run; whitespace that L1 turned against r's direction is reversed by cluster.
int64_t Layouter::place_piece(const ShapedRun& r, uint32_t lo, uint32_t hi, SBLevel level, float baseline, int64_t pen) {
    const std::vector<Shaped>& g = r.glyphs;
    const bool rtl = is_rtl(r.level);
    auto before = [&](uint32_t bound) {
        auto it = rtl ? std::partition_point(g.begin(), g.end(), [&](const Shaped& s) { return s.cluster >= bound; })
                      : std::partition_point(g.begin(), g.end(), [&](const Shaped& s) { return s.cluster < bound; });
        return uint32_t(it - g.begin());
    };
    const uint32_t a = rtl ? before(hi) : before(lo), b = rtl ? before(lo) : before(hi);
    if (a == b) return pen;
    Run run{style_.size, uint32_t(r.script), level, uint32_t(out_.glyphs.size()), b - a, lo, hi};
    auto emit = [&](uint32_t k) {
        out_.glyphs.push_back({g[k].id, float(pen + g[k].dx) * scale_, baseline - float(g[k].dy) * scale_, g[k].cluster, kStyleFont});
        pen += g[k].advance;
    };
    if (is_rtl(level) == rtl) {
        for (uint32_t k = a; k < b; ++k) emit(k);
    } else {
        for (uint32_t end = b; end > a;) {
            uint32_t begin = end - 1;
            while (begin > a && g[begin - 1].cluster == g[end - 1].cluster) --begin;
            for (uint32_t k = begin; k < end; ++k) emit(k);
            end = begin;
        }
    }
    out_.runs.push_back(run);
    return pen;
}

void Layouter::empty_line(uint32_t at, bool rtl) {
    Line line{};
    line.baseline = next_baseline();
    line.first = uint32_t(out_.runs.size());
    line.start = line.end = at;
    out_.lines.push_back(line);
    extents_.push_back({0, 0, rtl});
}

// Lines aligned in the wrap width, or in the widest line when the text does not wrap.
void Layouter::align(Vec2& extent) {
    float widest = 0;
    for (const LineExtent& e : extents_) widest = std::max(widest, float(e.width) * scale_);
    const float box = style_.max_width > 0 ? style_.max_width : widest;
    for (size_t i = 0; i < out_.lines.size(); ++i) {
        Line& line = out_.lines[i];
        const LineExtent& e = extents_[i];
        line.width = float(e.width) * scale_;
        line.left = aligned_left(style_.align, e.rtl, box, line.width);
        const float shift = line.left - float(e.left) * scale_;
        for (uint32_t r = line.first; r < line.first + line.count; ++r)
            for (uint32_t k = out_.runs[r].first; k < out_.runs[r].first + out_.runs[r].count; ++k) out_.glyphs[k].x += shift;
    }
    extent = {box, float(out_.lines.size()) * line_height_};
}

} // namespace

GlyphRuns lay_out(std::string_view utf8, const ShapingFont& font, const Style& style, Vec2& extent) {
    return Layouter(utf8, font, style).run(extent);
}

} // namespace dv::text
