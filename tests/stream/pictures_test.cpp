#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <thread>
#include <utility>

#include "davinci/lib/ink.hpp"
#include "stage.hpp"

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
    s.w->set(id, RenderOn{RenderMethod::NodeEncode});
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
