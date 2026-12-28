// An iPad's reader on a node's own records: what the node drew comes back bit by bit, and nothing else is ever shown.
#include <doctest/doctest.h>

#include <algorithm>

#include "memory_picture.hpp"
#include "stage.hpp"

using namespace dv;
using namespace streamtest;
using surface::Kind;

namespace {

constexpr float kWidth = 200, kHeight = 150;
// So many steps after a change, a picture that still goes as exact squares is sent at once again.
constexpr int kRest = 14;

// The iPad's follower, and the records it takes.
struct Ipad {
    explicit Ipad(Stream& s) : stream(s) {}

    // Takes the records put since the last time, and asks for a beginning as an iPad does.
    void take() {
        while (std::optional<std::vector<std::byte>> record = next()) take(*record);
    }
    void take(const std::vector<std::byte>& record) {
        if (waits_ && !surface::read(record)->head.begins) return;
        waits_ = !follower.take(record);
        if (!waits_) return;
        ++asked;
        stream.wanted = true;
    }
    std::optional<std::vector<std::byte>> next() {
        std::lock_guard g(stream.mu);
        return at < stream.puts.size() ? std::optional(stream.puts[at++].bytes) : std::nullopt;
    }
    const std::vector<uint8_t>& shown() const { return pixels.shown.back().rgba; }

    Stream& stream;
    RawDecoder decoder;
    MemoryPicture pixels{[this](const surface::Video& v) {
        const Raw* raw = decoder(v);
        return Decoded{raw->width, raw->rgba.data()};
    }};
    surface::Follower follower{pixels};
    size_t at = 0, asked = 0;

private:
    bool waits_ = false;
};

Spot moving(int step) {
    Spot s;
    const float x = -kWidth / 2 + 4 + 3 * float(step % 50), top = -kHeight / 2 + 4;
    s.rect = {x, top, x + 20, top + 20};
    return s;
}

} // namespace

TEST_CASE("surface reader: a still entity comes back bit by bit, opaque and see-through") {
    if (!device()) return;
    for (const float alpha : {1.f, 0.4f}) {
        CAPTURE(alpha);
        Stage s;
        Spot look = moving(3);
        look.ground = {0.1f, 0.2f, 0.7f, alpha};
        const Id id = s.spot({30, 20, 0}, {kWidth, kHeight}, look);
        s.step();
        Ipad ipad(s.stream(id));
        ipad.take();
        REQUIRE(ipad.pixels.shown.size() == 1);
        CHECK(ipad.pixels.shown[0].head.surface.alpha == (alpha < 1));
        CHECK(ipad.shown() == s.pixels(id));
        CHECK(ipad.asked == 0);
    }
}

TEST_CASE("surface reader: what moves as video is each step's picture exactly, also after a zoom") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    s.step(kRest);
    Ipad ipad(s.stream(id));
    for (int i = 0; i < 25; ++i) {
        s.w->set(id, moving(i));
        s.step();
        ipad.take();
        CHECK(ipad.shown() == s.pixels(id));
    }
    s.look_at({}, 1.2f);
    for (int i = 25; i < 45; ++i) {
        s.w->set(id, moving(i));
        s.step();
    }
    ipad.take();
    CHECK(ipad.pixels.shown.back().head.surface.width == uint32_t(kWidth * 1.2f));
    CHECK(ipad.shown() == s.pixels(id));
    const std::vector<surface::Record> sent = s.records(id);
    CHECK(std::ranges::count(sent, Kind::Video, &surface::Record::kind) > 30);
    CHECK(std::ranges::is_sorted(ipad.pixels.shown, {}, [](const MemoryPicture::Shown& p) { return p.head.step; }));
    CHECK(ipad.asked == 0);
}

TEST_CASE("surface reader: a page that takes many records is the old one or the new one, never both") {
    if (!device()) return;
    Stage s(nullptr, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.exact_rate = 60});
    s.step(20);
    Ipad ipad(s.stream(id));
    ipad.take();
    const std::vector<uint8_t> before = ipad.shown();
    ipad.pixels.shown.clear();
    Spot page;
    page.ground = {0.9f, 0.8f, 0.2f, 1};
    s.w->set(id, page);
    s.step(20);
    const size_t records = s.stream(id).puts.size() - ipad.at;
    ipad.take();
    const std::vector<uint8_t> after = s.pixels(id);
    CHECK(records >= 5);
    REQUIRE_FALSE(ipad.pixels.shown.empty());
    CHECK(std::ranges::all_of(ipad.pixels.shown, [&](const MemoryPicture::Shown& p) { return p.rgba == before || p.rgba == after; }));
    CHECK(ipad.shown() == after);
}

TEST_CASE("surface reader: after a missing record, or two in the wrong order, the last good picture stays until the stream begins again") {
    if (!device()) return;
    for (const bool swapped : {false, true}) {
        CAPTURE(swapped);
        RawEncoders encoders;
        Stage s(&encoders);
        const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
        s.w->set(id, PictureStream{.encoder = true});
        s.step(kRest);
        Ipad ipad(s.stream(id));
        int at = 0;
        const auto go = [&](int steps) {
            for (int i = 0; i < steps; ++i) {
                s.w->set(id, moving(at++));
                s.step();
            }
        };
        go(20);
        ipad.take();
        const std::vector<uint8_t> good = ipad.shown();
        const size_t shown = ipad.pixels.shown.size();
        go(2);
        const std::vector<std::byte> early = *ipad.next(), late = *ipad.next();
        REQUIRE(surface::read(early)->kind == Kind::Video);
        REQUIRE(surface::read(late)->kind == Kind::Video);
        ipad.take(late);
        if (swapped) ipad.take(early);
        CHECK(ipad.asked == 1);
        CHECK(ipad.pixels.shown.size() == shown);
        CHECK(ipad.shown() == good);
        for (int i = 0; i < 2; ++i) {
            go(4);
            ipad.take();
            CHECK(ipad.asked == 1);
            CHECK(ipad.shown() == s.pixels(id));
        }
    }
}
