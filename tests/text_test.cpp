#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <set>
#include <string>

#include "assets.hpp"
#include "scratch_dir.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

constexpr float kSize = 20;

Hash128 add_font_bytes(World& w, const std::vector<std::byte>& f) {
    REQUIRE(!f.empty());
    return text::add_font(w, f.data(), f.size());
}

// Inter, the shipped font, and a Noto subset with real Hebrew, Arabic, Thai and CJK glyphs for the tests.
struct Board {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Id root = lib.open();
    Hash128 font = add_font_bytes(*w, read_asset("fonts/InterVariable.ttf"));
    Hash128 noto = add_font_bytes(*w, read_test_file("fonts/NotoTestSubset.ttf"));
};

text::Style sized(float max_width = 0, text::Direction d = text::Direction::Auto) {
    text::Style s;
    s.size = kSize;
    s.max_width = max_width;
    s.direction = d;
    return s;
}

// A laid-out string and what tests read from it.
struct Laid {
    std::string s;
    text::GlyphRuns g;

    std::string line(size_t i) const { return s.substr(g.lines[i].start, g.lines[i].end - g.lines[i].start); }
    std::vector<text::Run> runs(size_t i) const {
        const text::Line& l = g.lines[i];
        return {g.runs.begin() + l.first, g.runs.begin() + l.first + l.count};
    }
    // The cluster of each glyph on a line, left to right.
    std::vector<uint32_t> clusters(size_t i) const {
        std::vector<uint32_t> out;
        for (const text::Run& r : runs(i))
            for (uint32_t k = r.first; k < r.first + r.count; ++k) out.push_back(g.glyphs[k].cluster);
        return out;
    }
    bool left_to_right(size_t i) const {
        float x = -1e9f;
        for (const text::Run& r : runs(i))
            for (uint32_t k = r.first; k < r.first + r.count; ++k) {
                if (g.glyphs[k].x < x) return false;
                x = g.glyphs[k].x;
            }
        return true;
    }
    uint32_t glyph_at(uint32_t cluster) const {
        for (const text::Glyph& gl : g.glyphs)
            if (gl.cluster == cluster) return gl.id;
        return UINT32_MAX;
    }
    // Where the characters starting at these bytes show on the first line, left to right.
    std::vector<uint32_t> order_of(const std::set<uint32_t>& bytes) const {
        std::vector<uint32_t> out;
        for (uint32_t c : clusters(0))
            if (bytes.count(c) && (out.empty() || out.back() != c)) out.push_back(c);
        return out;
    }
    // The bytes where each of the string's code points starts.
    std::set<uint32_t> starts_of(const std::string& piece) const {
        const size_t at = s.find(piece);
        std::set<uint32_t> out;
        for (size_t k = at; k < at + piece.size(); ++k)
            if ((uint8_t(s[k]) & 0xC0) != 0x80) out.insert(uint32_t(k));
        return out;
    }
};

Laid lay_in(Board& b, Hash128 font, std::string s, const text::Style& style = sized()) {
    Id t = text::create(*b.w, s, font, style, Placement{}, b.root);
    return {std::move(s), text::glyph_runs(*b.w, t)};
}

Laid lay(Board& b, std::string s, const text::Style& style = sized()) { return lay_in(b, b.font, std::move(s), style); }

// An ISO 15924 script tag as HarfBuzz packs it.
uint32_t tag(const char* s) { return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 | uint8_t(s[3]); }

// The code point a UTF-8 sequence starts with.
uint32_t code_point(const std::string& s, size_t at) {
    const auto c = [&](size_t k) { return uint32_t(uint8_t(s[at + k])); };
    if (c(0) < 0x80) return c(0);
    if (c(0) < 0xE0) return (c(0) & 0x1F) << 6 | (c(1) & 0x3F);
    if (c(0) < 0xF0) return (c(0) & 0x0F) << 12 | (c(1) & 0x3F) << 6 | (c(2) & 0x3F);
    return (c(0) & 0x07) << 18 | (c(1) & 0x3F) << 12 | (c(2) & 0x3F) << 6 | (c(3) & 0x3F);
}

} // namespace

TEST_CASE("text: a Hebrew word inside Latin is its own right-to-left run, shown in visual order") {
    Board b;
    Laid l = lay(b, "abc אבג def");
    REQUIRE(l.g.lines.size() == 1);
    CHECK(l.clusters(0) == std::vector<uint32_t>{0, 1, 2, 3, 8, 6, 4, 10, 11, 12, 13});
    CHECK(l.left_to_right(0));
    for (const text::Run& r : l.runs(0)) {
        CHECK(r.level == (r.script == tag("Hebr") && r.start < 10 ? 1u : 0u));
        CHECK(r.size == kSize);
        for (uint32_t k = r.first; k < r.first + r.count; ++k) CHECK((l.g.glyphs[k].cluster >= r.start && l.g.glyphs[k].cluster < r.end));
    }
}

TEST_CASE("text: every glyph names its font in the layout's font list, which holds the style's font at its weight") {
    Board b;
    text::Style bold = sized();
    bold.weight = 700;
    Laid l = lay(b, "Bold שלום", bold);
    REQUIRE(l.g.fonts.size() == 1);
    CHECK(l.g.fonts[0].payload == b.font);
    CHECK(l.g.fonts[0].weight == 700);
    for (const text::Glyph& g : l.g.glyphs) CHECK(g.font == 0);
}

TEST_CASE("text: an Arabic paragraph takes its direction from its first letter; Latin and digits inside it read left to right") {
    Board b;
    const std::string s = "مرحبا DaVinci 2026";
    Laid auto_dir = lay(b, s, sized(1000));
    REQUIRE(auto_dir.g.lines.size() == 1);
    CHECK(auto_dir.clusters(0) == std::vector<uint32_t>{11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 10, 8, 6, 4, 2, 0});
    CHECK(auto_dir.left_to_right(0));
    for (const text::Run& r : auto_dir.runs(0)) CHECK(r.level == (r.script == tag("Arab") ? 1u : 2u));
    const text::Line& line = auto_dir.g.lines[0];
    CHECK(line.left + line.width == doctest::Approx(1000));

    Laid ltr = lay(b, s, sized(1000, text::Direction::LeftToRight));
    CHECK(ltr.clusters(0) == std::vector<uint32_t>{8, 6, 4, 2, 0, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22});
    CHECK(ltr.g.lines[0].left == 0);
}

TEST_CASE("text: Hebrew and Arabic side by side in a Latin paragraph form one right-to-left stretch of two script runs") {
    Board b;
    Laid l = lay(b, "Hello עולם مرحبا world");
    REQUIRE(l.g.lines.size() == 1);
    CHECK(l.clusters(0) == std::vector<uint32_t>{0, 1, 2, 3, 4, 5, 23, 21, 19, 17, 15, 14, 12, 10, 8, 6, 25, 26, 27, 28, 29, 30});
    std::vector<uint32_t> scripts;
    for (const text::Run& r : l.runs(0)) scripts.push_back(r.script);
    CHECK(scripts == std::vector<uint32_t>{tag("Latn"), tag("Arab"), tag("Hebr"), tag("Arab"), tag("Latn")});
}

TEST_CASE("text: Arabic letters join, taking their initial, medial and final forms, and lam-alef is one ligature") {
    Board b;
    const uint32_t alone = lay_in(b, b.noto, "ب").g.glyphs.at(0).id;
    Laid three = lay_in(b, b.noto, "ببب");
    REQUIRE(three.g.glyphs.size() == 3);
    std::vector<uint32_t> forms;
    for (const text::Glyph& g : three.g.glyphs) forms.push_back(g.id);
    CHECK(alone != 0);
    CHECK(std::count(forms.begin(), forms.end(), alone) == 0);
    CHECK(std::set<uint32_t>(forms.begin(), forms.end()).size() == 3);
    Laid lam_alef = lay_in(b, b.noto, "لا");
    CHECK(lam_alef.g.glyphs.size() == 1);
}

TEST_CASE("text: Hebrew points, Thai marks and CJK come from the font, positioned by it") {
    Board b;
    Laid hebrew = lay_in(b, b.noto, "שָׁלוֹם");
    for (const text::Glyph& g : hebrew.g.glyphs) CHECK(g.id != 0);
    const std::vector<uint32_t> points = hebrew.clusters(0);
    CHECK(std::set<uint32_t>(points.begin(), points.end()).size() == 4);

    // A tone mark sits higher, or takes another form, over a vowel mark than straight over its consonant.
    Laid over_consonant = lay_in(b, b.noto, "ท่"), over_vowel = lay_in(b, b.noto, "ที่");
    REQUIRE(over_consonant.g.glyphs.size() == 2);
    REQUIRE(over_vowel.g.glyphs.size() == 3);
    const text::Glyph& a = over_consonant.g.glyphs[1];
    const text::Glyph& c = over_vowel.g.glyphs[2];
    CHECK((a.id != c.id || a.y != c.y));
    for (const text::Glyph& g : over_vowel.g.glyphs) CHECK(g.cluster == 0);

    Laid cjk = lay_in(b, b.noto, "日本語");
    for (const text::Glyph& g : cjk.g.glyphs) CHECK(g.id != 0);
    CHECK(cjk.g.lines[0].width == doctest::Approx(3 * kSize));
}

TEST_CASE("text: Hebrew, Arabic and Latin shaped by a font that has them keep their runs and visual order") {
    Board b;
    Laid l = lay_in(b, b.noto, "Hello עולם مرحبا world");
    REQUIRE(l.g.lines.size() == 1);
    std::vector<uint32_t> scripts;
    for (const text::Run& r : l.runs(0)) {
        scripts.push_back(r.script);
        std::vector<uint32_t> c;
        for (uint32_t k = r.first; k < r.first + r.count; ++k) c.push_back(l.g.glyphs[k].cluster);
        if (r.level % 2) CHECK(std::is_sorted(c.rbegin(), c.rend()));
        else CHECK(std::is_sorted(c.begin(), c.end()));
    }
    CHECK(scripts == std::vector<uint32_t>{tag("Latn"), tag("Arab"), tag("Hebr"), tag("Arab"), tag("Latn")});
    for (const text::Glyph& g : l.g.glyphs) CHECK(g.id != 0);
    CHECK(l.left_to_right(0));
}

TEST_CASE("text: embedding, override and isolate controls reorder as UAX #9 says") {
    Board b;
    Laid rlo = lay(b, "‮abc‬");
    CHECK(rlo.order_of(rlo.starts_of("abc")) == std::vector<uint32_t>{5, 4, 3});
    Laid lro = lay(b, "‭אב‬", sized(0, text::Direction::RightToLeft));
    CHECK(lro.order_of(lro.starts_of("אב")) == std::vector<uint32_t>{3, 5});
    // Inside a right-to-left embedding or isolate, Latin stays left to right but a trailing neutral moves to its left.
    for (const char* s : {"x ‫a b!‬ y", "x ⁧a b!⁩ y"}) {
        INFO(std::string(s));
        Laid l = lay(b, s);
        CHECK(l.order_of({0, 5, 7, 8, 13}) == std::vector<uint32_t>{0, 8, 5, 7, 13});
    }
    Laid fsi = lay(b, "⁨שלום⁩ abc");
    CHECK(fsi.order_of({3, 5, 7, 9, 15}) == std::vector<uint32_t>{9, 7, 5, 3, 15});
}

TEST_CASE("text: numbers in right-to-left text read left to right, with separators and Arabic-Indic digits; a minus sign moves") {
    Board b;
    Laid price = lay(b, "سعر 1,234.56 دولار");
    const std::set<uint32_t> number = price.starts_of("1,234.56");
    CHECK(price.order_of(number) == std::vector<uint32_t>(number.begin(), number.end()));
    auto x_of = [](const Laid& l, uint32_t cluster) {
        for (const text::Glyph& g : l.g.glyphs)
            if (g.cluster == cluster) return g.x;
        return NAN;
    };
    CHECK(x_of(price, 0) > x_of(price, 7));
    CHECK(x_of(price, 7) > x_of(price, 16));
    Laid indic = lay(b, "رقم ١٢٣");
    CHECK(indic.order_of(indic.starts_of("١٢٣")) == std::vector<uint32_t>{7, 9, 11});
    // UAX #9 W6 and N1: the hyphen-minus resolves right to left, so it shows after the digit.
    Laid minus = lay(b, "قيمة -5");
    CHECK(minus.order_of({9, 10}) == std::vector<uint32_t>{10, 9});
}

TEST_CASE("text: a space that ends a wrapped line inside a right-to-left stretch hangs at the paragraph's end, left to right") {
    Board b;
    const float first = lay(b, "abc אבג").g.lines[0].width;
    Laid l = lay(b, "abc אבג דהו xyz", sized(first + 1, text::Direction::LeftToRight));
    REQUIRE(l.g.lines.size() >= 2);
    CHECK(l.line(0) == "abc אבג ");
    CHECK(l.clusters(0).back() == 10);
    CHECK(l.g.lines[0].width == doctest::Approx(first));
    const std::vector<text::Run> runs = l.runs(0);
    CHECK(runs.back().start == 10);
    CHECK(runs.back().level == 0);
    CHECK(l.left_to_right(0));
}

TEST_CASE("text: an emoji ZWJ sequence, a skin-toned emoji and a flag each stay one cluster, never split across lines") {
    Board b;
    const std::string family = "👨‍👩‍👧", thumbs = "👍🏽", flag = "🇯🇵";
    for (const std::string& e : {family, thumbs, flag}) {
        Laid l = lay(b, e);
        for (const text::Glyph& g : l.g.glyphs) CHECK(g.cluster == 0);
    }
    Laid narrow = lay(b, family + thumbs + flag, sized(1));
    REQUIRE(narrow.g.lines.size() == 3);
    CHECK(narrow.g.lines[1].start == family.size());
    CHECK(narrow.g.lines[2].start == family.size() + thumbs.size());
}

TEST_CASE("text: End and Center follow a right-to-left paragraph, and a forced right-to-left direction applies to Latin too") {
    Board b;
    auto aligned = [](text::Align a, text::Direction d = text::Direction::Auto) {
        text::Style s = sized(300, d);
        s.align = a;
        return s;
    };
    const text::Line arabic_end = lay(b, "مرحبا", aligned(text::Align::End)).g.lines[0];
    CHECK(arabic_end.left == 0);
    const text::Line latin_end = lay(b, "Hello", aligned(text::Align::End)).g.lines[0];
    CHECK(latin_end.left + latin_end.width == doctest::Approx(300));
    const text::Line centred = lay(b, "مرحبا", aligned(text::Align::Center)).g.lines[0];
    CHECK(centred.left == doctest::Approx((300 - centred.width) / 2));

    Laid forced = lay(b, "Hello.", aligned(text::Align::Start, text::Direction::RightToLeft));
    CHECK(forced.g.lines[0].left + forced.g.lines[0].width == doctest::Approx(300));
    CHECK(forced.clusters(0).front() == 5);
    CHECK(forced.order_of(forced.starts_of("Hello")) == std::vector<uint32_t>{0, 1, 2, 3, 4});
}

TEST_CASE("text: brackets in right-to-left text are mirrored") {
    Board b;
    Laid ltr = lay(b, "()");
    Laid rtl = lay(b, "א(ב)");
    CHECK(rtl.glyph_at(2) == ltr.glyph_at(1));
    CHECK(rtl.glyph_at(5) == ltr.glyph_at(0));
}

TEST_CASE("text: a wrapped Hebrew paragraph keeps logical order down the lines, each right to left and aligned to its start") {
    Board b;
    std::string s;
    for (int i = 0; i < 6; ++i) s += "שלום עולם ";
    const float width = 150;
    Laid l = lay(b, s, sized(width));
    REQUIRE(l.g.lines.size() > 1);
    CHECK(l.g.lines.front().start == 0);
    for (size_t i = 0; i < l.g.lines.size(); ++i) {
        const text::Line& line = l.g.lines[i];
        if (i + 1 < l.g.lines.size()) CHECK(line.end == l.g.lines[i + 1].start);
        CHECK(line.width <= width);
        CHECK(line.left + line.width == doctest::Approx(width));
        std::vector<uint32_t> c = l.clusters(i);
        CHECK(std::is_sorted(c.rbegin(), c.rend()));
        CHECK(l.left_to_right(i));
    }
}

TEST_CASE("text: paragraphs each take their own direction; separators end lines and an empty text is one empty line") {
    Board b;
    Laid two = lay(b, "مرحبا\nHello", sized(300));
    REQUIRE(two.g.lines.size() == 2);
    CHECK(two.g.lines[0].left + two.g.lines[0].width == doctest::Approx(300));
    CHECK(two.g.lines[1].left == 0);
    CHECK(two.line(1) == "Hello");

    CHECK(lay(b, "a\n").g.lines.size() == 2);
    CHECK(lay(b, "a\r\nb").g.lines.size() == 2);
    Laid none = lay(b, "");
    REQUIRE(none.g.lines.size() == 1);
    CHECK(none.g.lines[0].count == 0);
    Laid separated = lay(b, "a b");
    REQUIRE(separated.g.lines.size() == 2);
    CHECK(separated.line(1) == "b");
}

TEST_CASE("text: a blank or neutral paragraph follows the direction of the one before it, or of the text's first letter") {
    Board b;
    auto starts_right = [](const Laid& l, size_t i) { return l.g.lines[i].left + l.g.lines[i].width == doctest::Approx(300); };
    Laid arabic = lay(b, "مرحبا\n\nمرحبا\n123\n", sized(300));
    REQUIRE(arabic.g.lines.size() == 5);
    for (size_t i = 0; i < 5; ++i) CHECK(starts_right(arabic, i));
    Laid leading = lay(b, "\nمرحبا", sized(300));
    CHECK(starts_right(leading, 0));
    Laid isolated = lay(b, "\n⁦abc⁩ مرحبا", sized(300));
    CHECK(starts_right(isolated, 0));
    Laid latin = lay(b, "Hello\n\n123", sized(300));
    for (const text::Line& l : latin.g.lines) CHECK(l.left == 0);
    Laid forced = lay(b, "مرحبا\n\n", sized(300, text::Direction::LeftToRight));
    for (const text::Line& l : forced.g.lines) CHECK(l.left == 0);
}

TEST_CASE("text: line separators, vertical tabs and form feeds end lines inside a paragraph, also at its end") {
    Board b;
    const std::vector<std::pair<const char*, size_t>> cases{
        {"a b", 2}, {"a ", 2}, {"a  ", 3}, {"a \nb", 3}, {"a\vb", 2},
        {"a\v", 2},      {"a\fb", 2},    {"a\f", 2},           {"a\u0085b", 2},   {"a b", 2}};
    for (const auto& [s, lines] : cases) {
        INFO(std::string(s));
        Laid l = lay(b, s);
        CHECK(l.g.lines.size() == lines);
        CHECK(l.g.lines.back().count == (std::string(s).back() == 'b' ? 1u : 0u));
    }
}

TEST_CASE("text: a language set by code picks its glyph forms and line breaks; none by default") {
    Board b;
    auto with_language = [](const char* tag, float max_width = 0) {
        text::Style s = sized(max_width);
        REQUIRE(text::set_language(s, tag));
        return s;
    };
    const char* const examples[][2] = {{"б", "sr"}, {"直", "ja"}, {"۴", "ur"}};
    for (const auto& [s, tag] : examples) {
        INFO(tag);
        CHECK(lay_in(b, b.noto, s).g.glyphs.at(0).id != lay_in(b, b.noto, s, with_language(tag)).g.glyphs.at(0).id);
    }

    // Japanese breaks strictly: no line starts with a small kana.
    const float width = 4.5f * kSize;
    Laid normal = lay_in(b, b.noto, "あいうえッお", sized(width));
    Laid japanese = lay_in(b, b.noto, "あいうえッお", with_language("ja", width));
    REQUIRE(normal.g.lines.size() == 2);
    REQUIRE(japanese.g.lines.size() == 2);
    CHECK(normal.line(1) == "ッお");
    CHECK(japanese.line(1) == "えッお");

    text::Style s = sized();
    CHECK(s.language[0] == 0);
    CHECK_FALSE(text::set_language(s, "zh-Hant-TW-u-nu-hanidec"));
    CHECK(s.language[0] == 0);
}

TEST_CASE("text: a tab or other control shows as a space") {
    Board b;
    Laid space = lay(b, "a b");
    Laid tab = lay(b, "a\tb");
    CHECK(tab.glyph_at(1) == space.glyph_at(1));
}

TEST_CASE("text: a mark on a tab keeps its own glyph; only the tab becomes a space, in either direction") {
    Board b;
    for (const auto& [plain, marked] : {std::pair<const char*, const char*>{"a\tb", "a\t́b"}, {"א\tב", "א\tְב"}}) {
        INFO(std::string(marked));
        Laid without = lay_in(b, b.noto, plain), with = lay_in(b, b.noto, marked);
        const uint32_t space = without.glyph_at(uint32_t(std::string(plain).find('\t')));
        const uint32_t tab_at = uint32_t(std::string(marked).find('\t'));
        int spaces = 0, glyphs = 0;
        for (const text::Glyph& g : with.g.glyphs)
            if (g.cluster == tab_at) spaces += g.id == space, ++glyphs;
        CHECK(glyphs == 2);
        CHECK(spaces == 1);
        CHECK(with.g.lines[0].width == doctest::Approx(without.g.lines[0].width));
    }
}

TEST_CASE("text: Chinese and Japanese break between characters, never before closing punctuation or after opening") {
    Board b;
    const float one = lay(b, "日").g.lines[0].width;
    REQUIRE(one > 0);
    Laid four = lay(b, "日本語日本語", sized(4.5f * one));
    REQUIRE(four.g.lines.size() == 2);
    CHECK(four.line(0) == "日本語日");
    CHECK(four.line(1) == "本語");

    const std::string s = "これは「引用」です。次の文、そして終わり。";
    for (int chars = 3; chars <= 10; ++chars) {
        Laid l = lay(b, s, sized((float(chars) + 0.5f) * one));
        CHECK(l.g.lines.size() > 1);
        for (size_t i = 0; i < l.g.lines.size(); ++i) {
            const std::string line = l.line(i);
            CHECK(line.rfind("」", 0) != 0);
            CHECK(line.rfind("、", 0) != 0);
            CHECK(line.rfind("。", 0) != 0);
            CHECK((line.size() < 3 || line.compare(line.size() - 3, 3, "「") != 0));
        }
    }
}

TEST_CASE("text: Thai breaks where UAX #14 allows without a dictionary, at spaces, and inside a word only past the line's width") {
    Board b;
    const std::string first = "ภาษาไทยไม่มีช่องว่างระหว่างคำ", second = "แต่มีช่องว่างระหว่างประโยค";
    const std::string s = first + " " + second;
    const float w1 = lay(b, first).g.lines[0].width, w2 = lay(b, second).g.lines[0].width;
    Laid halves = lay(b, s, sized(std::max(w1, w2) + 1));
    REQUIRE(halves.g.lines.size() == 2);
    CHECK(halves.g.lines[1].start == first.size() + 1);
    for (const text::Run& r : halves.runs(0)) CHECK(r.script == tag("Thai"));

    const size_t glyphs = lay(b, s).g.glyphs.size();
    Laid narrow = lay(b, s, sized(3 * kSize));
    CHECK(narrow.g.lines.size() > 4);
    CHECK(narrow.g.glyphs.size() == glyphs);
    for (const text::Line& line : narrow.g.lines) {
        const uint32_t c = code_point(s, line.start);
        const bool mark = c == 0x0E31 || (c >= 0x0E34 && c <= 0x0E3A) || (c >= 0x0E47 && c <= 0x0E4E);
        CHECK_FALSE(mark);
    }
}

TEST_CASE("text: its own install lays out changed texts each step, without the board library; installing twice adds nothing") {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    text::register_types(*w);
    const uint64_t hook = text::install(*w);
    CHECK(hook != 0);
    CHECK(text::install(*w) == 0);
    const Hash128 font = add_font_bytes(*w, read_asset("fonts/InterVariable.ttf"));
    Id id = w->create();
    text::Text t;
    t.utf8 = w->payloads().put("Hi", 2);
    t.nbytes = 2;
    t.font = font;
    t.style = sized();
    t.version = 1;
    w->set(id, t);
    w->step();
    CHECK(text::glyph_runs(*w, id).glyphs.size() == 2);
    w->remove_hook(hook);
}

TEST_CASE("text: a paragraph whose every glyph HarfBuzz deletes is an empty line") {
    Board b;
    const std::vector<std::byte> junk(64, std::byte{0x41});
    const Hash128 no_space = text::add_font(*b.w, junk.data(), junk.size());
    for (const char* s : {"​", "​‍﻿­️"}) {
        Laid l = lay_in(b, no_space, s);
        REQUIRE(l.g.lines.size() == 1);
        CHECK(l.g.lines[0].count == 0);
    }
    Laid later = lay_in(b, no_space, "abc\n​");
    REQUIRE(later.g.lines.size() == 2);
    CHECK(later.g.lines[0].count > 0);
    CHECK(later.g.lines[1].count == 0);
}

TEST_CASE("text: a very long word, as minified data, is cut into lines in one pass") {
    Board b;
    const std::string word(60000, 'x');
    const float x = lay(b, "x").g.lines[0].width;
    const float width = 3.5f * x;
    Laid l = lay(b, word + " tail", sized(width));
    REQUIRE(l.g.lines.size() == 20001);
    for (size_t i = 0; i + 1 < l.g.lines.size(); ++i) {
        CHECK(l.g.lines[i].width <= width);
        CHECK(l.g.lines[i].end == l.g.lines[i + 1].start);
    }
    CHECK(l.line(19999) == "xxx ");
    CHECK(l.line(20000) == "tail");
}

TEST_CASE("text: trailing isolate controls and zero-width characters hang with the spaces before them") {
    Board b;
    text::Style right = sized(300);
    right.align = text::Align::Right;
    const text::Line plain = lay(b, "abc", right).g.lines.at(0);
    for (const char* s : {"abc ", "abc ⁩", "abc ​", "abc ⁦ ⁩", "abc‎ "}) {
        INFO(s);
        const text::Line l = lay(b, s, right).g.lines.at(0);
        CHECK(l.width == doctest::Approx(plain.width));
        CHECK(l.left == doctest::Approx(plain.left));
    }
}

TEST_CASE("text: a word wider than the line breaks between its clusters; trailing spaces hang") {
    Board b;
    const std::string word = "Pneumonoultramicroscopicsilicovolcanoconiosis";
    Laid l = lay(b, word, sized(100));
    REQUIRE(l.g.lines.size() > 2);
    for (size_t i = 0; i < l.g.lines.size(); ++i) {
        CHECK(l.g.lines[i].width <= 100);
        if (i + 1 < l.g.lines.size()) CHECK(l.g.lines[i].end == l.g.lines[i + 1].start);
    }
    CHECK(l.g.lines.back().end == word.size());

    const float hello = lay(b, "Hello").g.lines[0].width, world = lay(b, "world").g.lines[0].width;
    Laid spaced = lay(b, "Hello     world", sized(std::max(hello, world) + 1));
    REQUIRE(spaced.g.lines.size() == 2);
    CHECK(spaced.line(0) == "Hello     ");
    CHECK(spaced.g.lines[0].width == doctest::Approx(hello));
}

TEST_CASE("text: each laid-out text records its layout version; its owner lays out again any layout it cannot read") {
    Board b;
    Id t = text::create(*b.w, "Hello", b.font, sized(), Placement{}, b.root);
    b.w->step();
    const text::Text stored = *b.w->get<text::Text>(t);
    CHECK(stored.layout_version == text::kLayoutVersion);
    CHECK_FALSE(text::needs_layout(*b.w, t));

    const std::vector<std::byte> junk(32, std::byte{7});
    const Hash128 corrupt = b.w->payloads().put(junk.data(), junk.size());
    const Hash128 lost{0x1234, 0x5678};
    // Corrupt, lost, as saved before layouts had versions, from a newer build, and recorded under another version.
    const std::vector<std::pair<Hash128, uint32_t>> unreadable{
        {corrupt, text::kLayoutVersion}, {lost, text::kLayoutVersion}, {corrupt, 0},
        {stored.layout, text::kLayoutVersion + 1}, {stored.layout, text::kOldestReadableLayout - 1}};
    for (const auto& [layout, version] : unreadable) {
        text::Text bad = stored;
        bad.layout = layout;
        bad.layout_version = version;
        b.w->set(t, bad);
        CHECK(text::needs_layout(*b.w, t));
        CHECK(text::glyph_runs(*b.w, t).lines.empty());
        b.w->step();
        CHECK(b.w->get<text::Text>(t)->layout == stored.layout);
        CHECK(b.w->get<text::Text>(t)->layout_version == text::kLayoutVersion);
        CHECK(text::glyph_runs(*b.w, t).glyphs.size() == 5);
    }
}

TEST_CASE("text: a saved board whose layout this build cannot read gets it laid out again when it loads") {
    ScratchDir dir;
    Hash128 font;
    Id t;
    {
        Board b;
        font = b.font;
        t = text::create(*b.w, "Hello", b.font, sized(), Placement{}, b.root);
        text::Text old = *b.w->get<text::Text>(t);
        const std::vector<std::byte> bare(5 * 16);
        old.layout = b.w->payloads().put(bare.data(), bare.size(), b.w->step_number());
        old.layout_version = 0;
        b.w->set(t, old);
        // Not stepped: the library would lay it out again before it is saved.
        save::Saver saver(*b.w, dir.path, 31);
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    l.world->payloads().local = l.world->payloads().backing = save::payload_reader(dir.path);
    REQUIRE(l.world->get<text::Text>(t)->layout_version == 0);
    board::Library lib(*l.world);
    lib.open();
    l.world->step();
    CHECK(l.world->get<text::Text>(t)->layout_version == text::kLayoutVersion);
    CHECK(text::glyph_runs(*l.world, t).glyphs.size() == 5);
    CHECK(text::glyph_runs(*l.world, t).fonts.at(0).payload == font);
}

TEST_CASE("text: a layout payload that does not check out reads as no layout") {
    Board b;
    Id t = text::create(*b.w, "Hello", b.font, sized(), Placement{}, b.root);
    text::Text stored = *b.w->get<text::Text>(t);
    std::vector<std::byte> bytes = *b.w->payloads().fetch(stored.layout);
    REQUIRE(!text::glyph_runs(*b.w, t).glyphs.empty());
    for (std::vector<std::byte> bad : {std::vector<std::byte>(bytes.begin(), bytes.end() - 1), std::vector<std::byte>(bytes.size() + 1)}) {
        std::copy(bytes.begin(), bytes.begin() + long(std::min(bytes.size(), bad.size())), bad.begin());
        stored.layout = b.w->payloads().put(bad.data(), bad.size());
        b.w->set(t, stored);
        CHECK(text::glyph_runs(*b.w, t).lines.empty());
    }
}

TEST_CASE("text: a layout that does not make sense, or asks for more drawing than its text needs, reads as no layout") {
    Board b;
    Id t = text::create(*b.w, "ab\ncd", b.font, sized(), Placement{}, b.root);
    const text::Text stored = *b.w->get<text::Text>(t);
    const text::GlyphRuns good = text::glyph_runs(*b.w, t);
    REQUIRE(good.lines.size() == 2);
    REQUIRE(good.runs.size() == 2);
    REQUIRE(good.glyphs.size() == 4);
    auto reads = [&](const text::GlyphRuns& g) {
        text::Text with = stored;
        const std::vector<std::byte> bytes = text::encode(g);
        with.layout = b.w->payloads().put(bytes.data(), bytes.size());
        b.w->set(t, with);
        return !text::glyph_runs(*b.w, t).lines.empty();
    };
    CHECK(reads(good));
    const std::vector<std::pair<const char*, std::function<void(text::GlyphRuns&)>>> broken{
        {"lines naming the same run", [](text::GlyphRuns& g) { g.lines[1].first = 0; }},
        {"lines out of order", [](text::GlyphRuns& g) { std::swap(g.lines[0].start, g.lines[1].start); }},
        {"a line past the text", [](text::GlyphRuns& g) { g.lines[1].end = 99; }},
        {"a line ending before it starts", [](text::GlyphRuns& g) { g.lines[0].end = 0; }},
        {"a line at no finite place", [](text::GlyphRuns& g) { g.lines[0].baseline = std::nanf(""); }},
        {"runs sharing glyphs", [](text::GlyphRuns& g) { g.runs[1].first = 0; }},
        {"a run with no glyphs", [](text::GlyphRuns& g) { g.runs[1].count = 0; }},
        {"a run ending before it starts", [](text::GlyphRuns& g) { std::swap(g.runs[0].start, g.runs[0].end); }},
        {"a run outside its line", [](text::GlyphRuns& g) { g.runs[0].end = 4; }},
        {"a level past UAX #9's", [](text::GlyphRuns& g) { g.runs[0].level = 999; }},
        {"a size no text has", [](text::GlyphRuns& g) { g.runs[0].size = 1e30f; }},
        {"a size that is not a number", [](text::GlyphRuns& g) { g.runs[0].size = std::nanf(""); }},
        {"a glyph the font lacks", [](text::GlyphRuns& g) { g.glyphs[0].id = 0xFFFFFF; }},
        {"a glyph at no finite place", [](text::GlyphRuns& g) { g.glyphs[1].x = std::nanf(""); }},
        {"a glyph at infinity", [](text::GlyphRuns& g) { g.glyphs[1].y = INFINITY; }},
        {"a cluster past the text", [](text::GlyphRuns& g) { g.glyphs[3].cluster = 123456; }},
        {"a cluster outside its run", [](text::GlyphRuns& g) { g.glyphs[0].cluster = 3; }},
        {"a font that is not listed", [](text::GlyphRuns& g) { g.glyphs[0].font = 1; }},
        {"a font that is not here", [](text::GlyphRuns& g) { g.fonts[0].payload = Hash128{9, 9}; }},
        {"no fonts for its glyphs", [](text::GlyphRuns& g) { g.fonts.clear(); }},
        {"no lines", [](text::GlyphRuns& g) { g.lines.clear(); g.runs.clear(); g.glyphs.clear(); }},
    };
    for (const auto& [what, breaks] : broken) {
        text::GlyphRuns g = good;
        breaks(g);
        INFO(what);
        CHECK_FALSE(reads(g));
    }

    // At most HarfBuzz's own limit of glyphs: 65,536 for a short text.
    text::GlyphRuns many = good;
    const text::Glyph first = good.glyphs[0];
    many.lines = {many.lines[0]};
    many.lines[0].count = 1;
    many.runs = {many.runs[0]};
    many.glyphs.assign(65536, first);
    many.runs[0].count = uint32_t(many.glyphs.size());
    CHECK(reads(many));
    many.glyphs.push_back(first);
    many.runs[0].count += 1;
    CHECK_FALSE(reads(many));
}

TEST_CASE("text: the font cache lets the least recently used fonts go past its byte budget, and keeps a few weights per font") {
    Board b;
    const size_t inter = read_asset("fonts/InterVariable.ttf").size(), noto = read_test_file("fonts/NotoTestSubset.ttf").size();
    text::set_font_cache_bytes(std::max(inter, noto));
    Laid before = lay(b, "Hello");
    lay_in(b, b.noto, "Hello");
    text::FontCacheUse use = text::font_cache_use();
    CHECK(use.fonts == 1);
    CHECK(use.bytes == noto);

    // Inter comes back, the same, and its glyph runs read again.
    Laid after = lay(b, "Hello");
    REQUIRE(after.g.glyphs.size() == before.g.glyphs.size());
    CHECK(std::memcmp(after.g.glyphs.data(), before.g.glyphs.data(), before.g.glyphs.size() * sizeof(text::Glyph)) == 0);
    CHECK(text::font_cache_use().bytes == inter);

    text::Style s = sized();
    for (int weight = 100; weight <= 900; weight += 50) {
        s.weight = float(weight);
        lay(b, "Hello", s);
    }
    CHECK(text::font_cache_use().weights == text::kFontWeightsKept);
    text::set_font_cache_bytes(text::kFontCacheBytes);
}

TEST_CASE("text: a style no text can have lays out at a usable one, so its own layout always reads") {
    Board b;
    text::Style odd = sized();
    odd.size = std::nanf("");
    odd.max_width = -INFINITY;
    odd.line_spacing = INFINITY;
    odd.weight = std::nanf("");
    Laid l = lay(b, "Hi", odd);
    REQUIRE(l.g.lines.size() == 1);
    CHECK(l.g.runs[0].size == text::Style{}.size);
    text::Style huge = sized();
    huge.size = 1e30f;
    CHECK(lay(b, "Hi", huge).g.runs.at(0).size == text::kMaxSize);
}

TEST_CASE("text: an iPad draws the owner's glyph runs and layout version as stored, without laying the text out itself") {
    // Node-made payloads are pulled when drawn: the first read asks for the layout.
    sync::Timing timing{60, 2, 2};
    Board node;
    sync::Server server(*node.w, 7, timing);
    std::unique_ptr<World> pad = test_world(0, size_t(1) << 30);
    sync::Client client(*pad, 13, timing);
    board::Library lib(*pad);
    lib.open();
    auto [x, y] = sync::loop_pair();
    server.attach(std::move(x));
    client.connect(std::move(y));
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            node.w->step();
            pad->step();
        }
    };
    run(6);
    REQUIRE(client.joined());
    Id t = text::create(*node.w, "Hello עולם", node.font, sized(60), Placement{}, node.root);
    // A stored layout the iPad would not make from the style it receives: wrapped, under a style that does not wrap.
    text::Text unwrapped = *node.w->get<text::Text>(t);
    unwrapped.style.max_width = 0;
    node.w->set(t, unwrapped);
    run(6);
    REQUIRE(pad->get<text::Text>(t));
    text::glyph_runs(*pad, t);
    run(6);
    const text::Text& mine = *node.w->get<text::Text>(t);
    const text::Text& theirs = *pad->get<text::Text>(t);
    CHECK(theirs.layout == mine.layout);
    CHECK(theirs.layout_version == text::kLayoutVersion);
    CHECK(theirs.style.max_width == 0);
    text::GlyphRuns a = text::glyph_runs(*node.w, t), c = text::glyph_runs(*pad, t);
    CHECK(c.lines.size() == 2);
    REQUIRE(a.glyphs.size() == c.glyphs.size());
    CHECK(std::memcmp(a.glyphs.data(), c.glyphs.data(), a.glyphs.size() * sizeof(text::Glyph)) == 0);
    CHECK(a.runs.size() == c.runs.size());
}
