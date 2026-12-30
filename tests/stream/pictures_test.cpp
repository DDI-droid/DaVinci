#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

#include "agent/red_png.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/render/world_data.hpp"
#include "slow_files.hpp"
#include "stage.hpp"
#include "test_world.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// dv.render on a node, from an entity's components to the picture a reader of its stream shows.
using namespace dv;
using namespace streamtest;
using surface::Kind;
using surface::Record;

namespace {

// Squares of this many steps without a change are still, by the usual rule.
constexpr int kStill = 7;
constexpr float kWidth = 200, kHeight = 150;
constexpr size_t kSquares = 4 * 3;

using Bytes = std::array<int, 4>;

size_t count(const std::vector<Record>& records, Kind kind) {
    return size_t(std::count_if(records.begin(), records.end(), [&](const Record& r) { return r.kind == kind; }));
}

size_t beginnings(const std::vector<Record>& records) {
    return size_t(std::count_if(records.begin(), records.end(), [](const Record& r) { return r.head.begins; }));
}

// A rectangle 20 by 20 that starts in the top left corner and moves right with each step, in the entity's own space.
Spot moving(int step, float y = 0) {
    Spot s;
    const float x = -kWidth / 2 + 4 + 3 * float(step % 50), top = -kHeight / 2 + 4 + y;
    s.rect = {x, top, x + 20, top + 20};
    return s;
}

// Keeps what a reader shows next to the run, for a person to look at.
void keep(const char* name, const Follower::Image& image) {
    const char* directory = std::getenv("DV_STREAM_IMAGES");
    if (!directory || !*directory) return;
    const std::string path = std::string(directory) + "/" + name + ".png";
    CHECK(stbi_write_png(path.c_str(), int(image.surface.width), int(image.surface.height), surface::kPixelBytes, image.rgba.data(), 0));
}

// Four bytes at a point of the entity's own space, for an entity whose surface has one pixel for each unit.
Bytes at(const Follower::Image& image, float x, float y) {
    const size_t px = size_t(x - image.surface.min.x), py = size_t(y - image.surface.min.y);
    const uint8_t* p = &image.rgba[(py * image.surface.width + px) * surface::kPixelBytes];
    return {p[0], p[1], p[2], p[3]};
}

bool at_white(const Follower::Image& image, float x, float y) { return at(image, x, y) == Bytes{255, 255, 255, 255}; }

} // namespace

TEST_CASE("node picture: a still entity arrives exactly, and then nothing is drawn or sent") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    Spot look;
    look.rect = {-50, -20, 10, 30};
    const Id id = s.spot({30, 20, 0}, {kWidth, kHeight}, look);
    s.w->set(id, PictureStream{.encoder = true});
    s.step();
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(f.shown().surface.width == uint32_t(kWidth));
    CHECK(f.shown().surface.height == uint32_t(kHeight));
    CHECK(f.shown().surface.min.x == doctest::Approx(-kWidth / 2));
    CHECK(f.shown().surface.max.y == doctest::Approx(kHeight / 2));
    CHECK_FALSE(f.shown().surface.alpha);
    CHECK(f.shown().rgba == s.pixels(id));
    CHECK(at(f.shown(), 0, 0) == Bytes{255, 0, 0, 255});
    CHECK(at(f.shown(), -50, 29) == Bytes{255, 0, 0, 255});
    CHECK(at(f.shown(), -51, 29)[0] == 0);
    CHECK(at(f.shown(), 11, 0)[0] == 0);
    CHECK(at(f.shown(), 11, 0)[3] == 255);
    keep("still", f.shown());

    const std::vector<Record> first = s.records(id);
    REQUIRE(first.size() == 1);
    CHECK(first[0].kind == Kind::Squares);
    CHECK(first[0].head.begins);
    CHECK(first[0].head.whole);
    CHECK(first[0].squares.size() == kSquares);
    s.step(60);
    CHECK(s.records(id).empty());
    CHECK(s.pictures->drawings() == 1);
    CHECK(encoders.opened == 0);
}

TEST_CASE("node picture: moving the entity sends nothing, because its picture is the same") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({0, 0, 0}, {60, 60});
    s.step(10);
    s.records(id);
    for (int i = 0; i < 20; ++i) {
        Placement p = *s.w->get<Placement>(id);
        p.pos.x = i;
        s.w->set(id, p);
        s.step();
    }
    CHECK(s.records(id).empty());
    CHECK(s.pictures->drawings() == 1);
}

TEST_CASE("node picture: a change in one square sends that one") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    s.step(2 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    s.records(id);
    Spot look;
    // Square 6 is the third of the second row: 128 to 192 across, 64 to 128 down.
    look.rect = {-kWidth / 2 + 130, -kHeight / 2 + 70, -kWidth / 2 + 180, -kHeight / 2 + 120};
    s.w->set(id, look);
    s.step(3 * kStill);
    const std::vector<Record> sent = s.records(id);
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].kind == Kind::Squares);
    REQUIRE(sent[0].squares.size() == 1);
    CHECK(sent[0].squares[0].index == 6);
    CHECK_FALSE(sent[0].head.begins);
    f.follow(s.stream(id));
    CHECK(f.exact());
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: what moves goes as video, exactly again once it stops, and then the encoder is free") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    s.step(2 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    s.records(id);
    for (int i = 0; i < 30; ++i) {
        s.w->set(id, moving(i));
        s.step();
        f.follow(s.stream(id));
        CHECK(f.shown().rgba == s.pixels(id));
    }
    const std::vector<Record> moved = s.records(id);
    // The first change after a rest is one square, exactly; from the second on it keeps changing.
    REQUIRE(count(moved, Kind::Video) >= 28);
    CHECK(beginnings(moved) == 0);
    CHECK(encoders.opened == 1);
    CHECK_FALSE(encoders.alpha);
    CHECK_FALSE(f.exact());

    s.step(2 * kStill);
    const std::vector<Record> after = s.records(id);
    CHECK(count(after, Kind::Video) == 0);
    CHECK(count(after, Kind::Squares) >= 1);
    f.follow(s.stream(id));
    CHECK(f.exact());
    CHECK(f.unusable() == 0);
    CHECK(f.shown().rgba == s.pixels(id));
    keep("moved", f.shown());
    s.step(30);
    CHECK(s.records(id).empty());
    const Clock::time_point enough = Clock::now() + std::chrono::seconds(20);
    while (encoders.sessions && Clock::now() < enough) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(encoders.sessions == 0);
}

TEST_CASE("node picture: a square that came to rest is exact while others go on moving beside it") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    s.step(2 * kStill);
    Follower f{RawDecoder{}};
    // The ground changes everywhere once, and then only the top row moves.
    for (int i = 0; i < 40; ++i) {
        Spot look = moving(i);
        look.ground = {0, 1, 0, 1};
        s.w->set(id, look);
        s.step();
    }
    f.follow(s.stream(id));
    CHECK(count(s.records(id), Kind::Video) >= 35);
    CHECK(encoders.sessions == 1);
    CHECK(f.shown().rgba == s.pixels(id));
    CHECK(std::all_of(f.shown().squares.begin() + 4, f.shown().squares.end(), [](Follower::Has h) { return h == Follower::Has::Exact; }));
}

TEST_CASE("node picture: without an encoder what moves goes as exact squares, and no more often than its rate") {
    if (!device()) return;
    struct Case {
        std::string name;
        int sessions;
        bool asks;
    };
    for (const Case& c : {Case{"code gives it none", 4, false}, Case{"none is free", 0, true}}) {
        CAPTURE(c.name);
        RawEncoders encoders;
        encoders.most = c.sessions;
        Stage s(&encoders);
        const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
        s.w->set(id, PictureStream{.encoder = c.asks, .exact_rate = 10});
        s.step(2 * kStill);
        s.w->set(id, moving(0));
        s.step(2);
        s.records(id);
        const uint64_t before = s.pictures->drawings();
        // Two seconds of steps: 60 a second when nothing says otherwise.
        for (int i = 0; i < 120; ++i) {
            s.w->set(id, moving(i + 1));
            s.step();
        }
        const uint64_t drawn = s.pictures->drawings() - before;
        CHECK(drawn >= 19);
        CHECK(drawn <= 22);
        const std::vector<Record> sent = s.records(id);
        CHECK(count(sent, Kind::Video) == 0);
        CHECK(sent.size() == drawn);
        CHECK(encoders.opened == 0);
        const std::vector<std::string> reports = std::exchange(s.reports, {});
        CHECK(reports.size() == (c.asks ? 1 : 0));
        s.step(2 * kStill);
        Follower f{RawDecoder{}};
        f.follow(s.stream(id));
        CHECK(f.exact());
        CHECK(f.shown().rgba == s.pixels(id));
    }
}

TEST_CASE("node picture: when more changes than goes out at once, every square gets its turn") {
    if (!device()) return;
    Stage s(nullptr, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.exact_rate = 60});
    for (int i = 0; i < 20; ++i) {
        Spot look;
        look.ground = {0, 0.5f + 0.02f * float(i), 1 - 0.02f * float(i), 1};
        s.w->set(id, look);
        s.step();
    }
    const std::vector<Record> sent = s.records(id);
    CHECK_FALSE(sent.front().head.whole);
    CHECK(sent.back().head.whole);
    s.step(20);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    CHECK(f.exact());
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: an entity no view shows is not drawn, unless code says so") {
    if (!device()) return;
    Stage s;
    const Id far = s.spot({5000, 0, 0}, {60, 60}), always = s.spot({5000, 500, 0}, {60, 60}), native = s.spot({0, 0, 0}, {60, 60});
    s.w->set(always, PictureStream{.unseen = true});
    s.w->remove<RenderOn>(native);
    s.step(5);
    CHECK_FALSE(s.pictures->picture(far));
    CHECK_FALSE(s.pictures->picture(native));
    CHECK(s.pictures->drawings() == 1);
    CHECK(s.records(always).size() == 1);
    s.look_at({5000, 0, 0});
    s.step(5);
    CHECK(s.pictures->drawings() == 2);
    CHECK(s.records(far).size() == 1);
    CHECK(s.records(always).empty());
    // It changes out of view, and is drawn when the view comes back.
    s.look_at({});
    for (int i = 0; i < 10; ++i) {
        s.w->set(far, moving(i));
        s.step();
    }
    CHECK(s.pictures->drawings() == 2);
    s.look_at({5000, 0, 0});
    s.step();
    CHECK(s.pictures->drawings() == 3);
}

TEST_CASE("node picture: zooming gives the picture more pixels, and the video goes on without a new beginning") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    int at = 0;
    const auto go = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            s.w->set(id, moving(at++));
            s.step();
        }
    };
    go(20);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    s.records(id);
    for (int i = 1; i <= 10; ++i) {
        s.look_at({}, 1 + 0.02f * float(i));
        go(1);
    }
    go(20);
    const std::vector<Record> sent = s.records(id);
    CHECK(beginnings(sent) == 0);
    CHECK(count(sent, Kind::Video) >= 25);
    CHECK(encoders.opened == 1);
    f.follow(s.stream(id));
    CHECK(f.unusable() == 0);
    CHECK(f.shown().surface.width == uint32_t(kWidth * 1.2f));
    CHECK(f.shown().surface.number == 2);
    CHECK(f.shown().surface.max.x == doctest::Approx(kWidth / 2));
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: of an entity larger than the view, what the view shows is drawn, and more when the view moves on") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({0, 0, 0}, {4000, 4000});
    s.step(2);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    // The view is 256 by 192, with a quarter more on each side.
    CHECK(f.shown().surface.width == 384);
    CHECK(f.shown().surface.height == 288);
    CHECK(f.shown().surface.min.x == doctest::Approx(-192));
    s.records(id);
    s.look_at({30, 0, 0});
    s.step(10);
    CHECK(s.records(id).empty());
    s.look_at({300, 0, 0});
    s.step();
    f.follow(s.stream(id));
    CHECK(f.shown().surface.min.x == doctest::Approx(300 - 192));
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: what two iPads show of one stream is one picture, of all that either shows and as sharp as the closer one needs it") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({}, {4000, 100});
    s.look_at({-1000, 0, 0});
    s.step();
    const Id other = s.w->create(Id{}), view = s.w->create(other), display = s.w->create(other);
    const auto look = [&](double x, float zoom) {
        ViewState v;
        v.camera = {x, 0, 0};
        v.zoom = zoom;
        s.w->set(view, v);
    };
    look(-700, 2);
    Screen screen;
    screen.size = {256, 192};
    s.w->set(display, screen);
    s.w->set(display, ScreenView{view});
    const Id copy = s.w->create(other);
    s.w->set(copy, *s.w->get<Placement>(id));
    s.w->set(copy, *s.w->get<Bounds>(id));
    s.w->set(copy, StreamSink{s.w->get<StreamSink>(id)->stream});
    s.w->set(copy, RenderOn{RenderMethod::NodeEncode});
    s.step(12);
    CHECK(s.pictures->picture(copy) == s.pictures->picture(id));
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(f.shown().surface.min.x <= -1128);
    CHECK(f.shown().surface.max.x >= -636);
    const auto density = [&] { return float(f.shown().surface.width) / (f.shown().surface.max.x - f.shown().surface.min.x); };
    CHECK(density() == doctest::Approx(2).epsilon(0.01));

    look(1900, 8);
    s.step(12);
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(f.shown().surface.max.x >= 1900);
    CHECK(f.shown().surface.width <= surface::kMaxSide);
    CHECK(density() > 2);
    const uint64_t drawings = s.pictures->drawings();
    s.step(12);
    CHECK(s.pictures->drawings() == drawings);
}

TEST_CASE("node picture: a lost video picture is repaired by the next one, without a new beginning") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    Follower f{RawDecoder{}};
    int at = 0;
    const auto go = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            s.w->set(id, moving(at++));
            s.step();
        }
    };
    go(20);
    f.follow(s.stream(id));
    uint32_t newest = 0;
    for (const Record& r : s.records(id)) newest = std::max(newest, r.video.number);
    REQUIRE(newest > 0);
    Stream& stream = s.stream(id);
    const uint64_t lost = stream.puts.size() + 1;
    f.lose_next();
    go(1);
    REQUIRE(s.records(id).front().video.number == newest + 1);
    {
        std::lock_guard g(stream.mu);
        stream.lost.push_back(lost);
    }
    go(1);
    const std::vector<Record> sent = s.records(id);
    CHECK(sent.front().video.number == newest + 2);
    CHECK(sent.front().video.after == newest);
    CHECK_FALSE(sent.front().head.begins);
    f.follow(stream);
    CHECK(f.unusable() == 0);
    CHECK(f.shown().rgba == s.pixels(id));
    go(5);
    f.follow(stream);
    CHECK(f.shown().rgba == s.pixels(id));
    CHECK(encoders.opened == 1);
}

TEST_CASE("node picture: a lost exact square is sent again") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.step(2 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    s.records(id);
    f.lose_next();
    s.w->set(id, moving(0));
    s.step();
    Stream& stream = s.stream(id);
    {
        std::lock_guard g(stream.mu);
        stream.lost.push_back(stream.puts.size());
    }
    s.step(2);
    const std::vector<Record> sent = s.records(id);
    REQUIRE(sent.size() == 2);
    REQUIRE(sent[1].squares.size() == 1);
    CHECK(sent[1].squares[0].index == sent[0].squares[0].index);
    f.follow(stream);
    CHECK(f.exact());
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: a reader who comes later gets a beginning, of a still picture and of a moving one") {
    if (!device()) return;
    for (const bool moves : {false, true}) {
        CAPTURE(moves);
        RawEncoders encoders;
        Stage s(&encoders);
        const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
        s.w->set(id, PictureStream{.encoder = true});
        for (int i = 0; i < 20; ++i) {
            if (moves) s.w->set(id, moving(i));
            s.step();
        }
        Follower late{RawDecoder{}};
        late.skip(s.stream(id));
        s.stream(id).wanted = true;
        for (int i = 20; i < 24; ++i) {
            if (moves) s.w->set(id, moving(i));
            s.step();
        }
        late.follow(s.stream(id));
        CHECK_FALSE(s.stream(id).wanted);
        CHECK(late.unusable() == 0);
        CHECK(late.shown().rgba == s.pixels(id));
    }
}

TEST_CASE("node picture: only a surface that has transparency says so, and gets a video with it") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    s.step();
    CHECK_FALSE(s.records(id).back().head.surface.alpha);
    for (int i = 0; i < 20; ++i) {
        Spot look = moving(i);
        look.ground = {0, 0, 0.5f, 0.5f};
        s.w->set(id, look);
        s.step();
    }
    const std::vector<Record> sent = s.records(id);
    CHECK(count(sent, Kind::Video) >= 18);
    CHECK(sent.back().head.surface.alpha);
    CHECK(encoders.alpha);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    CHECK(f.shown().rgba == s.pixels(id));
    CHECK(at(f.shown(), 50, 50)[3] == 128);
}

TEST_CASE("node picture: code changes how a playing video is sent, and the picture goes on") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    Follower f{RawDecoder{}};
    int at = 0;
    const auto go_with = [&](PictureStream how) {
        s.w->set(id, how);
        for (int i = 0; i < 10; ++i) {
            s.w->set(id, moving(at++));
            s.step();
        }
        f.follow(s.stream(id));
        CHECK(f.shown().rgba == s.pixels(id));
        CHECK(beginnings(s.records(id)) == (at == 10 ? 1 : 0));
    };
    go_with({.encoder = true});
    CHECK(encoders.bits > 0);
    CHECK(encoders.opened == 1);
    go_with({.encoder = true, .bits_per_second = 3'000'000});
    CHECK(encoders.bits == 3'000'000);
    CHECK(encoders.opened == 2);
    go_with({.encoder = false});
    CHECK(encoders.sessions == 0);
}

TEST_CASE("node picture: ink drawn on the node is the ink of the board's scene") {
    if (!device()) return;
    Stage s;
    std::vector<ink::Sample> path;
    for (int i = 0; i <= 40; ++i) {
        ink::Sample p;
        p.x = -60 + 3 * float(i);
        p.t = 8 * float(i);
        path.push_back(p);
    }
    ink::Brush brush;
    brush.size = 16;
    brush.thinning = 0;
    brush.streamline = 0;
    brush.color = {0, 0, 0, 1};
    const Id id = ink::create(*s.w, path, brush, {}, {}, s.lib.root());
    s.draw_on_node(id);
    s.step(3);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(f.shown().surface.alpha);
    CHECK(at(f.shown(), 0, 0) == Bytes{0, 0, 0, 255});
    CHECK(at(f.shown(), f.shown().surface.min.x, f.shown().surface.min.y)[3] == 0);
    CHECK(f.shown().rgba == s.pixels(id));
    keep("ink", f.shown());
}

TEST_CASE("node picture: an entity the node can't draw by its description goes out with its plain look, until it can") {
    if (!device()) return;
    Stage s;
    std::vector<ink::Sample> path;
    for (int i = 0; i <= 40; ++i) {
        ink::Sample p;
        p.x = -60 + 3 * float(i);
        p.t = 8 * float(i);
        path.push_back(p);
    }
    ink::Brush brush;
    brush.size = 16;
    brush.color = {0, 0, 0, 1};
    const Id id = ink::create(*s.w, path, brush, {}, {}, s.lib.root()), spot = s.spot({0, 60, 0}, {60, 60});
    // Its shader reads a Spot, which the ink has none of.
    s.w->set(id, RenderDescription{s.w->get<RenderDescription>(spot)->description});
    s.draw_on_node(id);
    s.step(2 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(at(f.shown(), 0, 0) == Bytes{0, 0, 0, 255});
    keep("plain", f.shown());
    REQUIRE(s.w->has<RenderFailure>(id));
    CHECK(std::string(s.w->get<RenderFailure>(id)->why).find("streamtest::Spot") != std::string::npos);

    Spot look;
    look.rect = {-50, -5, 50, 5};
    s.w->set(id, look);
    s.step(2 * kStill);
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(at(f.shown(), 0, 0) == Bytes{255, 0, 0, 255});
}

TEST_CASE("node picture: an entity with a new description keeps its look until all of it is here, and then shows the new one") {
    if (!device()) return;
    // What this board gets later is made on another one.
    Stage s, elsewhere;
    Spot look;
    look.rect = {-30, -30, 30, 30};
    const Id id = s.spot({0, 0, 0}, {60, 60}, look);
    s.step(2 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    REQUIRE(at(f.shown(), 20, 20) == Bytes{255, 0, 0, 255});

    render::Description half = *render::get(*s.w, s.w->get<RenderDescription>(id)->description);
    // Three corners of the four, so the lower right half stays empty.
    half.passes[0].commands[0].count[0] = render::Count::of(3);
    s.w->set(id, RenderDescription{render::put(*elsewhere.w, half)});
    s.step(2 * kStill);
    f.follow(s.stream(id));
    CHECK(at(f.shown(), 20, 20) == Bytes{255, 0, 0, 255});
    render::put(*s.w, half);
    s.step(2 * kStill);
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    CHECK(at(f.shown(), 20, 20)[3] == 0);
    CHECK(at(f.shown(), -20, -20) == Bytes{255, 0, 0, 255});
}

TEST_CASE("node picture: an entity that is deleted, or drawn elsewhere again, is not drawn here any more") {
    if (!device()) return;
    Stage s;
    const Id gone = s.spot({0, 0, 0}, {60, 60}), moved = s.spot({70, 0, 0}, {60, 60});
    s.step(3);
    CHECK(s.pictures->picture(gone));
    CHECK(s.pictures->picture(moved));
    s.w->destroy(gone);
    s.w->remove<RenderOn>(moved);
    s.step(2);
    CHECK_FALSE(s.pictures->picture(gone));
    CHECK_FALSE(s.pictures->picture(moved));
}

TEST_CASE("node picture: a square that changes once goes exactly, also beside one that keeps changing") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    s.step(2 * kStill);
    s.records(id);
    Spot look;
    look.rect = {-kWidth / 2 + 10, -kHeight / 2 + 10, -kWidth / 2 + 50, -kHeight / 2 + 50};
    for (int i = 0; i < 40; ++i) {
        look.colour = {1, 0.02f * float(i), 0, 1};
        // Square 10 is the third of the last row: 128 to 192 across, 128 to 150 down.
        if (i == 20) look.mark = {-kWidth / 2 + 135, -kHeight / 2 + 130, -kWidth / 2 + 155, -kHeight / 2 + 145};
        s.w->set(id, look);
        s.step();
    }
    size_t videos = 0, marks = 0;
    for (const Record& r : s.records(id)) {
        if (r.kind == Kind::Video) {
            ++videos;
            CHECK(r.video.squares == std::vector<uint32_t>{0});
        }
        marks += size_t(std::count_if(r.squares.begin(), r.squares.end(), [](const surface::Square& q) { return q.index == 10; }));
    }
    CHECK(videos >= 38);
    CHECK(marks == 1);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: an opaque entity has an opaque picture, wherever its edges fall between pixels") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    Follower f{RawDecoder{}};
    for (const float zoom : {0.77f, 1.01f, 1.2345f, 1.5f, 1.777f, 2.3f}) {
        CAPTURE(zoom);
        s.look_at({}, zoom);
        s.step(2 * kStill);
        f.follow(s.stream(id));
        CHECK(f.exact());
        CHECK_FALSE(f.shown().surface.alpha);
    }
    RawEncoders encoders;
    Stage moves(&encoders);
    moves.look_at({}, 1.2345f);
    const Id other = moves.spot({0, 0, 0}, {kWidth, kHeight});
    moves.w->set(other, PictureStream{.encoder = true});
    for (int i = 0; i < 20; ++i) {
        moves.w->set(other, moving(i));
        moves.step();
    }
    CHECK(encoders.opened == 1);
    CHECK_FALSE(encoders.alpha);
}

TEST_CASE("node picture: where nothing is drawn, a step costs the same however much is on the board") {
    if (!device()) return;
    Stage s;
    const auto fill = [&](int more) {
        for (int i = 0; i < more; ++i) {
            const Id id = s.w->create(s.lib.root());
            Placement p;
            p.pos = {double(i), 0, 0};
            s.w->set(id, p);
            s.w->set(id, Bounds{{-1, -1, 0}, {1, 1, 0}});
            s.w->set(id, ink::Stroke{});
        }
        s.w->step();
    };
    const auto cost = [&] {
        std::vector<double> took;
        for (int i = 0; i < 201; ++i) {
            const Clock::time_point start = Clock::now();
            s.w->step();
            took.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
        }
        std::nth_element(took.begin(), took.begin() + 100, took.end());
        return took[100];
    };
    fill(1'000);
    const double few = cost();
    fill(99'000);
    const double many = cost();
    MESSAGE("a step with nothing drawn here: " << few << " us with 1,000 strokes on the board, " << many << " us with 100,000");
    CHECK(many < 5 * few + 50);
}

TEST_CASE("node picture: a picture that plays keeps its encoder through a zoom, and gets the zoom's pixels once it rests") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.encoder = true});
    int at = 0;
    const auto play = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            s.w->set(id, moving(at++));
            s.step();
        }
    };
    play(20);
    for (int i = 1; i <= 10; ++i) {
        s.look_at({}, 1 + 0.05f * float(i));
        play(1);
    }
    play(20);
    const std::vector<Record> sent = s.records(id);
    CHECK(encoders.opened == 1);
    CHECK(beginnings(sent) == 1);
    CHECK(count(sent, Kind::Video) >= 48);
    CHECK(std::all_of(sent.begin(), sent.end(), [](const Record& r) { return r.head.surface.width <= 1280; }));
    s.step(3 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    CHECK(f.exact());
    CHECK(f.shown().surface.width == 1920);
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: code limits how often a playing video comes and how large it is") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.encoder = true, .video_rate = 15, .video_side = 640});
    s.step(20);
    CHECK(encoders.opened == 0);
    int at = 0;
    const auto play = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            s.w->set(id, moving(at++));
            s.step();
        }
    };
    play(30);
    s.records(id);
    play(60);
    const std::vector<Record> sent = s.records(id);
    CHECK(count(sent, Kind::Video) >= 14);
    CHECK(count(sent, Kind::Video) <= 16);
    CHECK(std::all_of(sent.begin(), sent.end(), [](const Record& r) { return r.head.surface.width == 640 && r.head.surface.height == 360; }));
    s.step(4 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    CHECK(f.exact());
    CHECK(f.shown().surface.width == 1280);
    CHECK(f.shown().rgba == s.pixels(id));
    CHECK(encoders.opened == 1);
}

TEST_CASE("node picture: a slow encoder, a zoom and a stream without room, and the reader ends with the surface") {
    if (!device()) return;
    RawEncoders encoders;
    encoders.takes_steps = 3;
    Stage s(&encoders, {640, 480});
    const Id id = s.spot({0, 0, 0}, {640, 480});
    s.w->set(id, PictureStream{.encoder = true});
    int under_way = 0, full = 0;
    for (int i = 0; i < 200; ++i) {
        if (i == 60) s.look_at({}, 0.5f);
        if (i == 120) s.look_at({}, 1.2f);
        if (i == 90) s.stream(id).room = false;
        if (i == 110) s.stream(id).room = true;
        s.w->set(id, moving(i));
        s.run(encoders);
        under_way += !s.picture(id).idle();
        full += !s.picture(id).free();
    }
    CHECK(under_way > 50);
    CHECK(full > 20);
    encoders.takes_steps = 0;
    s.step(5 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    CHECK(f.unusable() == 0);
    CHECK(f.exact());
    CHECK(f.shown().surface.width == 768);
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: one that only changes now and then gives its encoder back") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    for (int i = 0; i < 10; ++i) {
        s.w->set(id, moving(i));
        s.step();
    }
    REQUIRE(encoders.sessions == 1);
    const Clock::time_point enough = Clock::now() + std::chrono::seconds(8);
    for (int i = 0; encoders.sessions && Clock::now() < enough; ++i) {
        Spot look = moving(10);
        look.colour = {1, 0.1f * float(i % 10), 0, 1};
        s.w->set(id, look);
        s.step(kStill + 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    CHECK(encoders.sessions == 0);
}

TEST_CASE("node picture: one that waits for an encoder gets it once one is free, however seldom it is sent") {
    if (!device()) return;
    // An entity within the video's limit, and one that has to be drawn smaller to play.
    for (const uint32_t side : {0u, 640u}) {
        CAPTURE(side);
        RawEncoders encoders;
        encoders.most = 0;
        Stage s(&encoders, {1280, 720});
        const Id id = s.spot({0, 0, 0}, side ? Vec2{1280, 720} : Vec2{kWidth, kHeight});
        s.w->set(id, PictureStream{.encoder = true, .exact_rate = 4, .video_side = side});
        int at = 0;
        const auto play = [&] {
            s.w->set(id, moving(at++));
            s.step();
        };
        for (int i = 0; i < 40; ++i) play();
        CHECK(std::exchange(s.reports, {}).size() == 1);
        CHECK(count(s.records(id), Kind::Video) == 0);
        encoders.most = 1;
        const Clock::time_point enough = Clock::now() + std::chrono::seconds(8);
        while (!encoders.opened && Clock::now() < enough) {
            play();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(encoders.opened == 1);
        s.records(id);
        for (int i = 0; i < 20; ++i) play();
        CHECK(count(s.records(id), Kind::Video) >= 18);
    }
}

TEST_CASE("node picture: what keeps changing goes as video also when the stream seldom has room") {
    if (!device()) return;
    for (const uint32_t side : {0u, 640u}) {
        CAPTURE(side);
        RawEncoders encoders;
        Stage s(&encoders, {1280, 720});
        const Id id = s.spot({0, 0, 0}, side ? Vec2{1280, 720} : Vec2{kWidth, kHeight});
        s.w->set(id, PictureStream{.encoder = true, .video_side = side});
        s.step(3 * kStill);
        int at = 0;
        // Room in every so many steps.
        const auto play = [&](int steps, int every) {
            for (int i = 0; i < steps; ++i) {
                s.stream(id).room = i % every == every - 1;
                s.w->set(id, moving(at++));
                s.step();
            }
        };
        if (side) play(20, 1);
        s.records(id);
        play(200, 10);
        const std::vector<Record> sent = s.records(id);
        CHECK(count(sent, Kind::Video) >= 18);
        CHECK(encoders.opened == 1);
        if (side) CHECK(std::all_of(sent.begin(), sent.end(), [&](const Record& r) { return r.head.surface.width == side; }));
    }
}

TEST_CASE("node picture: beside a playing video the newest change goes ahead of squares that only get sharper") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.encoder = true});
    Follower f{RawDecoder{}};
    Spot look;
    look.rect = {-640, -360, -600, -320};
    int at = 0;
    const auto play = [&](int steps, bool everywhere) {
        for (int i = 0; i < steps; ++i, ++at) {
            look.colour = {1, 0.02f * float(at % 50), 0, 1};
            if (everywhere) look.ground = {0.9f, 0.8f, 0.2f + 0.05f * float(i), 1};
            s.w->set(id, look);
            s.step();
        }
    };
    play(10, true);
    play(kStill + 8, false);
    f.follow(s.stream(id));
    REQUIRE(std::count(f.shown().squares.begin(), f.shown().squares.end(), Follower::Has::Video) > 40);
    s.records(id);
    // The last of 20 by 12 squares: 1216 to 1280 across, 704 to 720 down.
    constexpr uint32_t kLast = 239;
    look.mark = {600, 348, 620, 356};
    play(1, false);
    const std::vector<Record> sent = s.records(id);
    CHECK(std::any_of(sent.begin(), sent.end(), [](const Record& r) {
        return std::any_of(r.squares.begin(), r.squares.end(), [](const surface::Square& q) { return q.index == kLast; });
    }));
    f.follow(s.stream(id));
    CHECK(at_white(f.shown(), 610, 352));
}

TEST_CASE("node picture: what changed once and was too much for one picture comes with the next ones, however slow the encoder") {
    if (!device()) return;
    RawEncoders encoders;
    encoders.takes_steps = 3;
    Stage s(&encoders, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.encoder = true});
    // 40 squares that keep changing, above 7 by 4 that are white first.
    Spot look;
    look.ground = {0.9f, 0.8f, 0.2f, 1};
    look.rect = {-640, -360, 0, -104};
    look.mark = {-640, 88, -192, 344};
    int at_step = 0;
    const auto play = [&](size_t pictures) {
        size_t videos = 0;
        const Clock::time_point enough = Clock::now() + std::chrono::seconds(20);
        for (; videos < pictures && Clock::now() < enough; videos += count(s.records(id), Kind::Video)) {
            look.colour = {1, 0.02f * float(at_step++ % 50), 0, 1};
            s.w->set(id, look);
            s.run(encoders);
        }
        CHECK(videos >= pictures);
    };
    play(5);
    look.mark = {};
    play(12);
    encoders.takes_steps = 0;
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    size_t white = 0;
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 7; ++column) white += at_white(f.shown(), -608 + 64 * float(column), 120 + 64 * float(row));
    CHECK(white == 0);
}

TEST_CASE("node picture: readers who come while a slow encoder works get a beginning, and those before them go on") {
    if (!device()) return;
    RawEncoders encoders;
    encoders.takes_steps = 3;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    std::vector<Follower> readers;
    readers.emplace_back(RawDecoder{});
    for (int i = 0; i < 160; ++i) {
        if (i % 40 == 39) readers.emplace_back(RawDecoder{}).join(s.stream(id));
        s.w->set(id, moving(i));
        s.run(encoders);
    }
    encoders.takes_steps = 0;
    s.step(3 * kStill);
    CHECK(beginnings(s.records(id)) == readers.size());
    for (Follower& f : readers) {
        f.follow(s.stream(id));
        CHECK(f.unusable() == 0);
        CHECK(f.exact());
        CHECK(f.shown().rgba == s.pixels(id));
    }
}

TEST_CASE("node picture: a payload that arrives draws only what lacked one") {
    if (!device()) return;
    // What this board gets later is made on another one.
    Stage s, elsewhere;
    std::vector<ink::Sample> path;
    for (int i = 0; i <= 40; ++i) {
        ink::Sample p;
        p.x = -60 + 3 * float(i);
        p.t = 8 * float(i);
        path.push_back(p);
    }
    ink::Brush brush;
    brush.size = 16;
    const Id drawn = ink::create(*elsewhere.w, path, brush, {}, {}, elsewhere.lib.root());
    elsewhere.step();
    const ink::Stroke stroke = *elsewhere.w->get<ink::Stroke>(drawn);
    const PayloadBytes& outline = *elsewhere.w->payloads().get(stroke.outline);

    s.spot({0, -60, 0}, {60, 60});
    s.step(5);
    REQUIRE(s.pictures->drawings() == 1);
    s.w->payloads().put("nobody's", 8);
    s.step(2);
    CHECK(s.pictures->drawings() == 1);

    const Id ink = s.w->create(s.lib.root()), other = s.spot({0, 60, 0}, {60, 60});
    s.w->set(ink, Placement{});
    s.w->set(ink, *elsewhere.w->get<Bounds>(drawn));
    s.w->set(ink, stroke);
    s.draw_on_node(ink);
    render::Description description = *render::get(*s.w, s.w->get<RenderDescription>(other)->description);
    description.passes[0].name = "another";
    s.w->set(other, RenderDescription{render::put(*elsewhere.w, description)});
    s.step(5);
    CHECK(std::exchange(s.reports, {}).size() == 1);
    s.records(ink);
    s.w->payloads().put(outline.data(), outline.size());
    s.step(2);
    CHECK(s.records(ink).size() == 1);
    Follower f{RawDecoder{}};
    f.follow(s.stream(ink));
    CHECK(at(f.shown(), 0, 0)[3] == 255);
    const uint64_t before = s.pictures->drawings();
    render::put(*s.w, description);
    s.step(2);
    CHECK(s.records(other).size() == 1);
    CHECK(s.pictures->drawings() == before + 1);
}

TEST_CASE("node picture: an image is drawn once it is decoded, and one that changes keeps its old look until then") {
    if (!device()) return;
    Stage s;
    constexpr int kSide = 64;
    const auto encoded = [](std::array<uint8_t, 4> colour) {
        std::vector<uint8_t> texels;
        for (int i = 0; i < kSide * kSide; ++i) texels.insert(texels.end(), colour.begin(), colour.end());
        int length = 0;
        unsigned char* png = stbi_write_png_to_mem(texels.data(), kSide * 4, kSide, kSide, 4, &length);
        REQUIRE(png);
        const std::vector<unsigned char> out(png, png + length);
        STBIW_FREE(png);
        return out;
    };
    const std::vector<unsigned char> red = encoded({255, 0, 0, 255}), blue = encoded({0, 0, 255, 255});
    const Id shown = image::create(*s.w, red.data(), red.size(), Placement{}, s.lib.root());
    s.draw_on_node(shown);
    s.w->set(shown, PictureStream{.exact_rate = 60});
    load_all(*s.w);
    s.step(2);
    Follower f{RawDecoder{}};
    // The surface's red is a little stronger than the image's, so neither comes out pure.
    const auto shows = [&](size_t much, size_t little) {
        f.follow(s.stream(shown));
        const Bytes pixel = at(f.shown(), 0, 0);
        CHECK(pixel[much] > 200);
        CHECK(pixel[little] < 80);
        CHECK(pixel[3] == 255);
    };
    shows(0, 2);

    s.w->set(shown, image::Image{s.w->payloads().put(blue.data(), blue.size(), s.w->step_number()), kSide, kSide, 4, 0});
    s.w->step();
    shows(0, 2);
    load_all(*s.w);
    s.step(2);
    shows(2, 0);
    CHECK(s.reports.empty());
}

TEST_CASE("node picture: a node never sends the area, neither of an image that isn't decoded yet nor of what it can't draw") {
    if (!device()) return;
    Stage s;
    Placement large;
    large.scale = {16, 16, 1};
    const Id photo = image::create(*s.w, kRedPng, sizeof(kRedPng), large, s.lib.root()), broken = s.w->create(s.lib.root());
    const Id torn = image::create(*s.w, kRedPng, sizeof(kRedPng) - 20, large, s.lib.root());
    REQUIRE(torn);
    s.w->set(broken, Placement{});
    s.w->set(broken, Bounds{{-30, -30, 0}, {30, 30, 0}});
    // Its shader reads a Spot, which this one has none of.
    s.w->set(broken, RenderDescription{s.patterned});
    for (const Id id : {photo, broken, torn}) s.draw_on_node(id);
    s.w->step();
    CHECK(s.pictures->drawings() == 0);
    load_all(*s.w);
    s.step(2 * kStill);
    REQUIRE(s.w->has<RenderFailure>(broken));
    REQUIRE(s.w->has<RenderFailure>(torn));
    CHECK(std::string(s.w->get<RenderFailure>(torn)->why).starts_with(std::string(model::kItsFile) + "can't be drawn here: "));
    CHECK(s.records(broken).empty());
    CHECK(s.records(torn).empty());
    CHECK(s.pictures->drawings() == 1);
    CHECK(beginnings(s.records(photo)) == 1);
    Follower f{RawDecoder{}};
    f.follow(s.stream(photo));
    CHECK(f.exact());
    CHECK(f.shown().rgba == s.pixels(photo));
    CHECK(std::exchange(s.reports, {}).size() == 2);
}

TEST_CASE("node picture: a description that is still being read from the files is no error, and what it draws comes once it is there") {
    if (!device()) return;
    const std::unique_ptr<World> elsewhere = test_world(0);
    SlowFiles files(
        [&](Hash128 h, std::vector<std::byte>& out) {
            const PayloadBytes* bytes = elsewhere->payloads().get(h);
            if (bytes) out.assign(bytes->begin(), bytes->end());
            return bytes != nullptr;
        },
        std::chrono::milliseconds(20));
    Stage s;
    s.w->payloads().backing = files.reader();
    const Id shown = s.spot({0, 0, 0}, {60, 60});
    render::Description description = *render::get(*s.w, s.w->get<RenderDescription>(shown)->description);
    description.passes[0].name = "another";
    s.w->set(shown, RenderDescription{render::put(*elsewhere, description)});
    s.w->step();
    CHECK(s.pictures->drawings() == 0);
    CHECK(std::exchange(s.reports, {}).empty());
    load_all(*s.w);
    s.step();
    CHECK(s.pictures->drawings() == 1);
}

TEST_CASE("node picture: an encoder that fails is left alone for a while, and what moves goes exactly meanwhile") {
    if (!device()) return;
    RawEncoders encoders;
    encoders.fails = true;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    for (int i = 0; i < 40; ++i) {
        s.w->set(id, moving(i));
        s.step();
    }
    CHECK(encoders.opened == 1);
    CHECK(std::exchange(s.reports, {}).size() == 1);
    s.step(2 * kStill);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    CHECK(f.exact());
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: code that asks for an encoder where none can be had hears so once") {
    if (!device()) return;
    for (const bool any : {false, true}) {
        CAPTURE(any);
        RawEncoders encoders;
        encoders.shares = false;
        Stage s(any ? &encoders : nullptr);
        const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
        s.w->set(id, PictureStream{.encoder = true});
        for (int i = 0; i < 30; ++i) {
            s.w->set(id, moving(i));
            s.step();
        }
        CHECK(std::exchange(s.reports, {}).size() == 1);
        CHECK(count(s.records(id), Kind::Video) == 0);
        s.step(2 * kStill);
        Follower f{RawDecoder{}};
        f.follow(s.stream(id));
        CHECK(f.exact());
        CHECK(f.shown().rgba == s.pixels(id));
    }
}

TEST_CASE("node picture: a page that turns is shown at once, however many records it takes") {
    if (!device()) return;
    Stage s(nullptr, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.exact_rate = 60});
    s.step(20);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    REQUIRE(f.exact());
    s.records(id);
    const std::vector<uint8_t> before = f.shown().rgba;
    Spot page;
    page.ground = {0.9f, 0.8f, 0.2f, 1};
    s.w->set(id, page);
    for (int i = 0; i < 20; ++i) {
        s.step();
        f.follow(s.stream(id));
        const bool old = f.shown().rgba == before, turned = f.shown().rgba == s.pixels(id);
        CHECK((old || turned));
    }
    CHECK(f.shown().rgba == s.pixels(id));
    CHECK(s.records(id).size() >= 5);
}

TEST_CASE("node picture: a surface that got smaller leaves nothing of the larger one in its video") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(id, PictureStream{.encoder = true});
    for (int i = 0; i < 30; ++i) {
        if (i == 10) s.look_at({}, 0.8f);
        s.w->set(id, moving(i));
        s.step();
    }
    RawDecoder decoder;
    const Raw* video = nullptr;
    Follower f{[&](const surface::Video& v) { return video = decoder(v); }};
    f.follow(s.stream(id));
    REQUIRE(video);
    CHECK(encoders.opened == 1);
    const uint32_t width = f.shown().surface.width, height = f.shown().surface.height;
    REQUIRE(width == 160);
    size_t left = 0;
    for (size_t i = 0; i < video->rgba.size(); ++i) {
        const size_t pixel = i / surface::kPixelBytes;
        if (pixel % video->width >= width || pixel / video->width >= height) left += video->rgba[i] != 0;
    }
    CHECK(left == 0);
}

TEST_CASE("node picture: no step waits for a picture that goes, and a new one begins only after it") {
    if (!device()) return;
    constexpr int kLongMs = 400;
    Stage s;
    const Id id = s.spot({0, 0, 0}, {60, 60});
    s.step(2 * kStill);
    const auto slow = [&]() -> Stream& { return s.stream(id); };
    slow().takes_ms = kLongMs;
    const auto change = [&](float red) {
        Spot look;
        look.ground = {red, 0, 0, 1};
        s.w->set(id, look);
    };
    change(1);
    s.w->step();
    for (int waited = 0; !slow().taking && waited < 5000; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(slow().taking);

    s.w->remove<RenderOn>(id);
    const Clock::time_point from = Clock::now();
    s.w->step();
    CHECK_FALSE(s.pictures->picture(id));
    s.w->set(id, RenderOn{RenderMethod::NodeEncode});
    s.w->step();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    CHECK_MESSAGE(ms < kLongMs / 4.0, ms << " ms");
    CHECK_FALSE(s.pictures->picture(id));
    REQUIRE(slow().taking);
    for (int waited = 0; !s.pictures->picture(id) && waited < 5000; ++waited) {
        s.w->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    s.step();
    const std::vector<Record> anew = s.records(id);
    REQUIRE_FALSE(anew.empty());
    CHECK(anew.front().head.begins);
}

TEST_CASE("node picture: a change right after its entity is wired to another stream is drawn there, while the picture before it goes") {
    if (!device()) return;
    Stage s;
    // Several, as which picture is looked at last is by chance.
    std::vector<Id> spots;
    for (int i = 0; i < 8; ++i) spots.push_back(s.spot({0, 0, 0}, {60, 60}));
    s.step(2 * kStill);
    const auto paint = [&](float red) {
        Spot look;
        look.ground = {red, 0, 0, 1};
        for (const Id id : spots) s.w->set(id, look);
    };
    for (const Id id : spots) s.stream(id).takes_ms = 1000;
    paint(0.5f);
    s.w->step();
    const Clock::time_point enough = Clock::now() + std::chrono::seconds(5);
    while (!std::all_of(spots.begin(), spots.end(), [&](Id id) { return s.stream(id).taking.load(); })) {
        REQUIRE(Clock::now() < enough);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    for (const Id id : spots) s.draw_on_node(id);
    s.step();
    std::vector<std::vector<uint8_t>> before;
    for (const Id id : spots) before.push_back(s.pixels(id));
    paint(1);
    // One without an encoder has its turn some steps after the last.
    s.step(2 * kStill);
    for (size_t i = 0; i < spots.size(); ++i) CHECK(s.pixels(spots[i]) != before[i]);
}

TEST_CASE("node picture: what the machines write of a picture on its entity draws nothing") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({0, 0, 0}, {60, 60});
    s.step(2 * kStill);
    REQUIRE(s.pictures->drawings() == 1);
    for (int i = 1; i <= 5; ++i) {
        s.w->set(id, StreamState{float(i)});
        s.w->set(id, StreamEnd{kMainMachine, 1});
        s.w->set(id, PictureState{float(i)});
        s.w->set(id, RenderFailure{0, {char('0' + i)}});
        s.step();
    }
    CHECK(s.pictures->drawings() == 1);
}

TEST_CASE("node picture: one that no view has shown for a while gives its memory back, and comes again when a view does") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.step(2);
    Follower f{RawDecoder{}};
    f.follow(s.stream(id));
    s.look_at({5000, 0, 0});
    s.step(300);
    CHECK(s.picture(id).pixels());
    s.step(400);
    CHECK_FALSE(s.picture(id).pixels());
    s.look_at({});
    s.step(2);
    f.follow(s.stream(id));
    CHECK(f.exact());
    CHECK(f.shown().surface.number == 2);
    CHECK(f.unusable() == 0);
    REQUIRE(s.picture(id).pixels());
    CHECK(f.shown().rgba == s.pixels(id));
}

TEST_CASE("node picture: one the GPU has no room for is left out until it is smaller, and the others go on") {
    if (!device()) return;
    constexpr float kHuge = 8192;
    if (device()->limits().storage_range >= uint64_t(kHuge * kHuge) * surface::kPixelBytes) {
        MESSAGE("not tried: this GPU has room for the largest");
        return;
    }
    Stage s(nullptr, {kHuge, kHuge});
    const Id huge = s.spot({0, 0, 0}, {kHuge, kHuge}), small = s.spot({0, 0, 0}, {60, 60});
    s.step(5);
    CHECK(s.pictures->drawings() == 1);
    CHECK(s.records(small).size() == 1);
    CHECK(std::exchange(s.reports, {}).size() == 1);
    s.look_at({}, 0.125f);
    s.step(150);
    Follower f{RawDecoder{}};
    f.follow(s.stream(huge));
    REQUIRE(f.exact());
    CHECK(f.shown().surface.width == 1024);
}

TEST_CASE("node picture: RenderOn alone draws and sends nothing; the picture goes into the stream that code wired, and stops with the wire, which stays as code made it") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({}, {60, 60}), wired = s.w->get<StreamSink>(id)->stream;
    s.w->remove<StreamSink>(id);
    s.step(3);
    CHECK(s.pictures->drawings() == 0);
    CHECK(stream::unwired(*s.w, id));
    const Id nowhere = s.w->create(s.lib.root());
    s.w->set(id, StreamSink{nowhere});
    s.step(3);
    CHECK(s.pictures->drawings() == 0);
    CHECK(stream::unwired(*s.w, id));
    s.w->set(id, StreamSink{wired});
    CHECK_FALSE(stream::unwired(*s.w, id));
    s.step();
    CHECK(s.records(id).size() == 1);
    s.w->remove<RenderOn>(id);
    s.step();
    CHECK_FALSE(s.pictures->picture(id));
    REQUIRE(s.w->has<StreamSink>(id));
    CHECK(s.w->get<StreamSink>(id)->stream == wired);
    CHECK(s.w->has<StreamSource>(wired));
}

TEST_CASE("node picture: a video isn't drawn here, wired or not, and says so") {
    const auto w = test_world(0, size_t(1) << 30);
    board::Library lib(*w);
    lib.open();
    const Id node = w->create(), stream = w->create(node), id = video::create(*w, "none", 4, {}, lib.root());
    w->add<StreamSource>(stream);
    w->set(id, StreamSink{stream});
    REQUIRE(stream::unwired(*w, id));
    CHECK(std::string_view(stream::unwired(*w, id)).starts_with("it is a video"));
    // One that an agent's own shader draws is that shader's.
    w->set(id, RenderDescription{Hash128{5, 6}});
    CHECK_FALSE(stream::unwired(*w, id));
}

TEST_CASE("node picture: what a picture is drawn with stays, however many others the same step draws") {
    if (!device()) return;
    Stage s;
    const Id one = s.spot({0, 0, 0}, {60, 60}), other = s.spot({0, 0, 0}, {60, 60});
    s.step();
    render::Description another = *render::get(*s.w, s.w->get<RenderDescription>(other)->description);
    another.passes[0].name = "another";
    s.w->set(other, RenderDescription{render::put(*s.w, another)});
    s.step();
    const render::DeviceHandle target = device()->create_texture({64, 64, render::kWorkingFormat, render::kUseAttachment});
    render::Renderer r(*s.w, *device(), s.lib.order());
    render::ViewParams view;
    view.screen = {64, 64};
    const auto draw = [&](Id only) { r.render(view, target, 64, 64, {true, ~0u, only}); };
    draw(one);
    for (uint64_t i = 0; i < 2 * render::kKeepRenderings; ++i) draw(other);
    CHECK(r.stats().descriptions == 2);
    for (uint64_t i = 0; i < render::kKeepRenderings + 2; ++i) {
        s.w->step();
        draw(other);
    }
    CHECK(r.stats().descriptions == 1);
    device()->destroy(target);
}

TEST_CASE("node picture: from the change to its record, and what it weighs") {
    if (!device()) return;
    Stage s(nullptr, {1280, 720});
    const Id id = s.spot({0, 0, 0}, {1280, 720});
    s.w->set(id, PictureStream{.exact_rate = 60});
    s.step(2 * kStill);
    s.records(id);
    Stream& stream = s.stream(id);
    std::vector<double> took;
    size_t bytes = 0;
    for (int i = 0; i < 40; ++i) {
        const Clock::time_point changed = Clock::now();
        s.w->set(id, moving(i));
        s.step();
        took.push_back(std::chrono::duration<double, std::milli>(stream.puts.back().at - changed).count());
        bytes += stream.puts.back().bytes.size();
    }
    CHECK(s.records(id).size() == 40);
    std::sort(took.begin(), took.end());
    MESSAGE("exact squares of 1280x720: " << took[took.size() / 2] << " ms from change to record (median), " << took[took.size() * 95 / 100] << " ms (95%), "
                                          << bytes / took.size() << " bytes a change");
}

namespace {

// How long the GPU's driver compiles in these tests, and the longest a step may take beside that.
constexpr int kCompilingMs = 200;
constexpr double kLongStep = 100;

struct SlowToCompile {
    SlowToCompile() { device()->compiling_ms = kCompilingMs; }
    ~SlowToCompile() { device()->compiling_ms = 0; }
};

// Another colour in every step.
Spot playing(int step) { return {{0, 0, 0.5f + float(step % 50) / 100, 1}}; }

// Whether the whole picture has one colour, as the flat look does.
bool is_flat(const std::vector<uint8_t>& pixels) {
    for (size_t i = surface::kPixelBytes; i < pixels.size(); ++i)
        if (pixels[i] != pixels[i - surface::kPixelBytes]) return false;
    return true;
}

} // namespace

TEST_CASE("node picture: a new shader is compiled beside the steps, and until then the old picture stays and others go on") {
    if (!device()) return;
    Stage s;
    const Id id = s.spot({-40, 0, 0}, {60, 60}), plays = s.spot({40, 0, 0}, {60, 60});
    s.step(2 * kStill);
    REQUIRE_FALSE(is_flat(s.pixels(id)));
    s.records(plays);

    const SlowToCompile slow;
    const int asked = device()->asked;
    s.w->set(id, RenderDescription{s.flat});
    Longest steps;
    const Clock::time_point from = Clock::now();
    int before = 0;
    for (; s.pictures->picture(id) && !is_flat(s.pixels(id)); ++before) {
        REQUIRE(Clock::now() - from < std::chrono::seconds(20));
        s.w->set(plays, playing(before));
        steps.of([&] { s.w->step(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    MESSAGE("longest step " << steps.ms << " ms beside " << kCompilingMs << " ms of compiling, and " << before << " steps until the new picture");
    CHECK(s.pictures->picture(id));
    CHECK(Clock::now() - from >= std::chrono::milliseconds(kCompilingMs));
    CHECK(before > 1);
    CHECK(steps.ms < kLongStep);
    CHECK(device()->asked == asked + 1);
    CHECK(s.records(plays).size() > 1);
    s.step();
}

TEST_CASE("node picture: an entity whose look and values change in one step keeps its last picture until the new look is compiled") {
    if (!device()) return;
    Spot green;
    green.ground = {0, 1, 0, 1};
    // Without the component, the new look brings the values itself.
    for (const bool removed : {false, true}) {
        CAPTURE(removed);
        Stage s;
        const Id id = s.spot({0, 0, 0}, {60, 60});
        s.step(2 * kStill);
        Follower f{RawDecoder{}};
        f.follow(s.stream(id));
        REQUIRE(f.exact());
        const std::vector<uint8_t> old = f.shown().rgba;

        const SlowToCompile slow;
        if (removed) {
            render::Description own = *render::get(*s.w, s.flat);
            render::Resource values;
            values.name = "spot";
            values.origin = render::Origin::Constant;
            values.data.resize(sizeof(green));
            std::memcpy(values.data.data(), &green, sizeof(green));
            own.resources[3] = values;
            s.w->remove<Spot>(id);
            s.w->set(id, RenderDescription{render::put(*s.w, own)});
        } else {
            s.w->set(id, green);
            s.w->set(id, RenderDescription{s.flat});
        }
        const Clock::time_point enough = Clock::now() + std::chrono::seconds(20);
        int before = 0;
        for (; f.shown().rgba == old; ++before) {
            REQUIRE(Clock::now() < enough);
            s.w->step();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            f.follow(s.stream(id));
        }
        CHECK(before > 1);
        CHECK(is_flat(f.shown().rgba));
        CHECK(at(f.shown(), 0, 0) == Bytes{0, 255, 0, 255});
        CHECK_FALSE(s.w->has<RenderFailure>(id));
        s.step();
        CHECK(s.records(id).size() == 2);
    }
}

TEST_CASE("node picture: no step compiles a shader, neither what draws an entity nor what makes a picture of it, as squares and as video") {
    if (!device()) return;
    RawEncoders encoders;
    Stage s(&encoders);
    // What makes the pictures is there before the first step, as the node opens its GPU beside its steps.
    const int asked = device()->asked, by_the_steps = device()->asked_by_the_steps;
    const Id still = s.spot({-60, 0, 0}, {60, 60}), plays = s.spot({0, 0, 0}, {kWidth, kHeight});
    s.w->set(plays, PictureStream{.encoder = true});
    for (int i = 0; i < 20; ++i) {
        Spot look = moving(i);
        look.ground = {0, 0, 0.5f, i < 10 ? 1.0f : 0.5f};
        s.w->set(plays, look);
        s.step();
    }
    CHECK(count(s.records(plays), Kind::Video) >= 10);
    s.w->set(still, RenderDescription{s.flat});
    s.step(2 * kStill);
    CHECK(count(s.records(plays), Kind::Squares) >= 1);
    CHECK(is_flat(s.pixels(still)));
    CHECK(device()->asked > asked);
    CHECK(device()->asked_by_the_steps == by_the_steps);
}

TEST_CASE("node picture: the first picture of an entity is never a stand-in for a shader that is still being compiled") {
    if (!device()) return;
    Stage s;
    s.step();
    const SlowToCompile slow;
    std::vector<ink::Sample> path;
    for (int i = 0; i <= 40; ++i) path.push_back({float(i) * 2, 0, 0.5f, float(i) * 8});
    const Id line = ink::create(*s.w, path, ink::Brush{}, {}, Placement{}, s.lib.root());
    s.w->set(line, Spot{});
    s.w->set(line, RenderDescription{s.flat});
    s.draw_on_node(line);
    const Clock::time_point enough = Clock::now() + std::chrono::seconds(20);
    while (!s.pictures->drawings() || !s.picture(line).idle()) {
        REQUIRE(Clock::now() < enough);
        if (!s.pictures->drawings()) s.w->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(is_flat(s.pixels(line)));
    s.step();
}

TEST_CASE("node picture: one that changes every few seconds beside one that plays is compiled for once, and none of its changes makes a long step") {
    if (!device()) return;
    Stage s;
    const Id now_and_then = s.spot({-40, 0, 0}, {60, 60}), plays = s.spot({40, 0, 0}, {60, 60});
    s.w->set(now_and_then, RenderDescription{s.flat});
    s.w->set(plays, PictureStream{.exact_rate = 60});
    s.step();
    const SlowToCompile slow;
    const int asked = device()->asked;
    Longest steps;
    for (int change = 1; change <= 3; ++change) {
        const uint64_t before = s.pictures->drawings();
        const Clock::time_point enough = Clock::now() + std::chrono::seconds(20);
        for (int i = 0; s.pictures->drawings() < before + render::kKeepRenderings + 2; ++i) {
            REQUIRE(Clock::now() < enough);
            s.w->set(plays, playing(i));
            steps.of([&] { s.w->step(); });
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        s.w->set(now_and_then, Spot{{0, float(change) / 4, 0, 1}});
        steps.of([&] { s.w->step(); });
    }
    s.step();
    CHECK(device()->asked == asked);
    CHECK_MESSAGE(steps.ms < kLongStep, steps.ms << " ms");
}
