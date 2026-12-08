#include "text_layout.hpp"

#include <algorithm>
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
};

// What aligning a line needs, in font units: where its shown part starts and how wide that is.
struct LineExtent {
    int64_t left, width;
    bool rtl;
};

using ClusterRange = std::pair<uint32_t, uint32_t>;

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

// UAX #14 per byte: whether a line may or must break after it.
std::vector<char> breaks_of(std::string_view s) {
    std::vector<char> out(s.size());
    if (!s.empty()) set_linebreaks_utf8(reinterpret_cast<const utf8_t*>(s.data()), s.size(), nullptr, out.data());
    return out;
}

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
    SBCodepoint code_point(uint32_t at) const;
    uint32_t separator_start(uint32_t start, uint32_t end) const;
    void paragraph(SBParagraphRef p, uint32_t start, uint32_t end);
    void itemize(SBParagraphRef p, uint32_t start, uint32_t end);
    void shape(ShapedRun& r, uint32_t start, uint32_t end);
    void add_clusters(uint32_t run);
    bool is_control(uint32_t at) const;
    bool hangs(uint32_t at) const;
    bool may_break_before(uint32_t at) const;
    bool must_break_before(uint32_t at) const;
    uint32_t next_opportunity(uint32_t i) const;
    uint32_t fitting(uint32_t i, uint32_t j, double max) const;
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
      scripts_(scripts_of(seq_, s.size())), breaks_(breaks_of(s)), buffer_(hb_buffer_create()) {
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
    bool rtl = is_rtl(base_level());
    for (uint32_t at = 0; at < n;) {
        SBParagraphRef p = SBAlgorithmCreateParagraph(bidi_, at, n - at, base_level());
        const uint32_t end = at + uint32_t(SBParagraphGetLength(p));
        const uint32_t content = separator_start(at, end);
        rtl = is_rtl(SBParagraphGetBaseLevel(p));
        paragraph(p, at, content);
        SBParagraphRelease(p);
        open_end = content != end;
        at = end;
    }
    // Empty text, or a separator at its end, leaves an empty last line.
    if (open_end) empty_line(n, rtl);
    align(extent);
    out_.fonts = {{font_.id, style_.weight}};
    return std::move(out_);
}

SBLevel Layouter::base_level() const {
    if (style_.direction == Direction::LeftToRight) return 0;
    if (style_.direction == Direction::RightToLeft) return 1;
    return SBLevelDefaultLTR;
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
    for (ClusterRange r : break_lines()) place_line(p, rtl, r);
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

// Shaped with the paragraph as context; no language, since HarfBuzz's default comes from the process locale.
void Layouter::shape(ShapedRun& r, uint32_t start, uint32_t end) {
    hb_buffer_clear_contents(buffer_);
    hb_buffer_add_utf8(buffer_, s_.data() + start, int(end - start), r.start - start, int(r.end - r.start));
    hb_buffer_set_direction(buffer_, is_rtl(r.level) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_set_script(buffer_, r.script);
    unsigned flags = HB_BUFFER_FLAG_DEFAULT;
    if (r.start == start) flags |= HB_BUFFER_FLAG_BOT;
    if (r.end == end) flags |= HB_BUFFER_FLAG_EOT;
    hb_buffer_set_flags(buffer_, hb_buffer_flags_t(flags));
    hb_shape(font_.font, buffer_, nullptr, 0);
    unsigned n = 0;
    const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buffer_, &n);
    const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buffer_, &n);
    r.glyphs.resize(n);
    for (unsigned i = 0; i < n; ++i) {
        const uint32_t cluster = info[i].cluster + start;
        r.glyphs[i] = is_control(cluster) ? Shaped{space_, cluster, space_advance_, 0, 0}
                                          : Shaped{info[i].codepoint, cluster, pos[i].x_advance, pos[i].x_offset, pos[i].y_offset};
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

bool Layouter::hangs(uint32_t at) const {
    const SBBidiType t = SBCodepointGetBidiType(code_point(at));
    return t == SBBidiTypeWS || t == SBBidiTypeS;
}

bool Layouter::may_break_before(uint32_t at) const {
    return at > 0 && (breaks_[at - 1] == LINEBREAK_ALLOWBREAK || breaks_[at - 1] == LINEBREAK_MUSTBREAK);
}

bool Layouter::must_break_before(uint32_t at) const { return at > 0 && breaks_[at - 1] == LINEBREAK_MUSTBREAK; }

// The next cluster a line may start at, after i.
uint32_t Layouter::next_opportunity(uint32_t i) const {
    uint32_t j = i + 1;
    while (j < clusters_.size() && !may_break_before(clusters_[j].start)) ++j;
    return j;
}

// How far from i a word that is too wide fills a line: at least one cluster, at most up to its trailing spaces.
uint32_t Layouter::fitting(uint32_t i, uint32_t j, double max) const {
    uint32_t shown = j;
    while (shown > i + 1 && clusters_[shown - 1].hangs) --shown;
    uint32_t k = i + 1;
    int64_t width = clusters_[i].advance;
    while (k < shown && double(width + clusters_[k].advance) <= max) width += clusters_[k++].advance;
    return k < shown ? k : j;
}

// Greedy filling at UAX #14 opportunities; trailing spaces never count against the width.
std::vector<ClusterRange> Layouter::break_lines() const {
    const uint32_t n = uint32_t(clusters_.size());
    const bool wraps = style_.max_width > 0;
    const double max = wraps ? double(style_.max_width) / double(scale_) : 0;
    std::vector<ClusterRange> lines;
    uint32_t start = 0, i = 0;
    int64_t width = 0, hanging = 0;
    auto end_line = [&](uint32_t at) {
        lines.push_back({start, at});
        start = at;
        width = hanging = 0;
    };
    while (i < n) {
        const uint32_t j = next_opportunity(i);
        int64_t word = 0, trail = 0;
        for (uint32_t k = i; k < j; ++k) {
            if (clusters_[k].hangs) {
                trail += clusters_[k].advance;
            } else {
                word += trail + clusters_[k].advance;
                trail = 0;
            }
        }
        if (wraps && word > 0 && double(width + hanging + word) > max) {
            if (i > start) {
                end_line(i);
                continue;
            }
            const uint32_t k = fitting(i, j, max);
            if (k < j) {
                i = k;
                end_line(k);
                continue;
            }
        }
        width += hanging + word;
        hanging = trail;
        i = j;
        if (i < n && must_break_before(clusters_[i].start)) end_line(i);
    }
    lines.push_back({start, n});
    return lines;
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
