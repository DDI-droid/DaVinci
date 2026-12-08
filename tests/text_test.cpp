#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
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

TEST_CASE("text: a tab or other control shows as a space") {
    Board b;
    Laid space = lay(b, "a b");
    Laid tab = lay(b, "a\tb");
    CHECK(tab.glyph_at(1) == space.glyph_at(1));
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
    run(6);
    REQUIRE(pad->get<text::Text>(t));
    text::glyph_runs(*pad, t);
    run(6);
    const text::Text& mine = *node.w->get<text::Text>(t);
    const text::Text& theirs = *pad->get<text::Text>(t);
    CHECK(theirs.layout == mine.layout);
    CHECK(theirs.layout_version == text::kLayoutVersion);
    text::GlyphRuns a = text::glyph_runs(*node.w, t), c = text::glyph_runs(*pad, t);
    REQUIRE(a.glyphs.size() == c.glyphs.size());
    CHECK(std::memcmp(a.glyphs.data(), c.glyphs.data(), a.glyphs.size() * sizeof(text::Glyph)) == 0);
    CHECK(a.runs.size() == c.runs.size());
}
