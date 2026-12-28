// What an iPad shows of a node's records: each step's picture once it has all come, and never an earlier one after it.
#include <doctest/doctest.h>

#include <algorithm>
#include <numeric>
#include <string>

#include "memory_picture.hpp"

using namespace dv;
using namespace dv::surface;
using streamtest::Decoded;
using streamtest::MemoryPicture;

namespace {

constexpr uint32_t kWidth = 200, kHeight = 130;

using Rgba = std::vector<uint8_t>;

// A picture in which every pixel is another, so that a square in the wrong place shows.
Rgba picture(uint32_t width, uint32_t height, uint8_t seed, bool alpha = false) {
    Rgba out;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x)
            for (uint32_t v : {x + seed, y * 3 + seed, x ^ y, alpha ? x + y : 255}) out.push_back(uint8_t(v));
    return out;
}

Head head(uint64_t step, uint32_t number = 1, uint32_t width = kWidth, uint32_t height = kHeight) {
    Head h;
    h.whole = h.last = true;
    h.step = step;
    h.surface.number = number;
    h.surface.width = width;
    h.surface.height = height;
    h.surface.max = {float(width), float(height)};
    return h;
}

Head beginning(Head h) {
    h.begins = true;
    return h;
}

Head more_comes(Head h) {
    h.last = false;
    return h;
}

Head with_gaps(Head h) {
    h.whole = h.last = false;
    return h;
}

std::vector<uint32_t> all_squares(const Head& h) {
    std::vector<uint32_t> out(square_count(h.surface.width, h.surface.height));
    std::iota(out.begin(), out.end(), 0u);
    return out;
}

std::vector<std::byte> exact(const Head& h, const Rgba& from, const std::vector<uint32_t>& indices) {
    std::vector<std::vector<std::byte>> packed;
    std::vector<Square> squares;
    const size_t stride = size_t(h.surface.width) * kPixelBytes;
    for (uint32_t i : indices) {
        const Area a = square_area(h.surface.width, h.surface.height, i);
        pack(from.data() + a.y * stride + size_t(a.x) * kPixelBytes, stride, a.width, a.height, packed.emplace_back());
    }
    for (size_t i = 0; i < indices.size(); ++i) squares.push_back({indices[i], packed[i]});
    return write_squares(h, squares);
}

std::vector<std::byte> exact(const Head& h, const Rgba& from) { return exact(h, from, all_squares(h)); }

std::vector<std::byte> video(const Head& h, uint32_t number, uint32_t after, const std::vector<uint32_t>& squares) {
    const std::byte any[] = {std::byte(1)};
    return write_video(h, {number, after, squares, any});
}

// Pixels of one picture with a few squares of another.
Rgba mixed(const Head& h, Rgba on, const Rgba& from, const std::vector<uint32_t>& squares) {
    for (uint32_t i : squares) {
        const Area a = square_area(h.surface.width, h.surface.height, i);
        for (uint32_t y = a.y; y < a.y + a.height; ++y)
            for (uint32_t x = a.x * kPixelBytes; x < (a.x + a.width) * kPixelBytes; ++x) on[size_t(y) * h.surface.width * kPixelBytes + x] = from[size_t(y) * h.surface.width * kPixelBytes + x];
    }
    return on;
}

const Rgba kFirst = picture(kWidth, kHeight, 1), kSecond = picture(kWidth, kHeight, 90), kThird = picture(kWidth, kHeight, 170);

} // namespace

TEST_CASE("surface follower: exact squares rebuild a picture bit by bit, opaque and see-through") {
    for (const bool alpha : {false, true}) {
        CAPTURE(alpha);
        const Rgba drawn = picture(kWidth, kHeight, 5, alpha);
        Head h = beginning(head(7));
        h.surface.alpha = alpha;
        MemoryPicture pixels;
        Follower f(pixels);
        CHECK(f.take(exact(h, drawn)));
        REQUIRE(pixels.shown.size() == 1);
        CHECK(pixels.shown[0].rgba == drawn);
        CHECK(pixels.shown[0].head.step == 7);
        CHECK(pixels.shown[0].head.surface.alpha == alpha);
    }
}

TEST_CASE("surface follower: half a picture is never shown") {
    MemoryPicture pixels;
    Follower f(pixels);
    CHECK(f.take(exact(beginning(with_gaps(head(1))), kFirst, {0, 1, 2, 3, 4, 5})));
    CHECK(pixels.shown.empty());
    CHECK(f.take(exact(head(1), kFirst, {6, 7, 8, 9, 10, 11})));
    REQUIRE(pixels.shown.size() == 1);
    CHECK(pixels.shown[0].rgba == kFirst);

    CHECK(f.take(exact(more_comes(head(2)), kSecond, {0, 1, 2})));
    CHECK(pixels.shown.size() == 1);
    CHECK(f.take(exact(head(2), kSecond, {3})));
    REQUIRE(pixels.shown.size() == 2);
    CHECK(pixels.shown[1].rgba == mixed(head(2), kFirst, kSecond, {0, 1, 2, 3}));
}

TEST_CASE("surface follower: what came of a step is shown once a record of a later one comes") {
    MemoryPicture pixels;
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    f.take(exact(more_comes(head(2)), kSecond, {0, 1}));
    CHECK(f.take(exact(more_comes(head(3)), kThird, {2})));
    REQUIRE(pixels.shown.size() == 2);
    CHECK(pixels.shown[1].head.step == 2);
    CHECK(pixels.shown[1].rgba == mixed(head(2), kFirst, kSecond, {0, 1}));
}

TEST_CASE("surface follower: sharper squares of the same step are shown too") {
    MemoryPicture pixels;
    Follower f(pixels);
    f.take(exact(beginning(head(4)), kFirst));
    CHECK(f.take(exact(head(4), kSecond, {5})));
    REQUIRE(pixels.shown.size() == 2);
    CHECK(pixels.shown[1].rgba == mixed(head(4), kFirst, kSecond, {5}));
}

TEST_CASE("surface follower: the old surface stays until the new one is whole") {
    const Rgba large = picture(300, 100, 40);
    MemoryPicture pixels;
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    const Head next = head(2, 2, 300, 100);
    CHECK(f.take(exact(with_gaps(next), large, {0, 1, 2, 3, 4})));
    CHECK(pixels.shown.size() == 1);
    CHECK(f.take(exact(head(3, 2, 300, 100), large, {5, 6, 7, 8, 9})));
    REQUIRE(pixels.shown.size() == 2);
    CHECK(pixels.shown[1].head.surface.width == 300);
    CHECK(pixels.shown[1].rgba == large);
}

TEST_CASE("surface follower: only the squares a video picture names take their pixels from it") {
    MemoryPicture pixels([](const Video&) { return Decoded{kWidth, kSecond.data()}; });
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    CHECK(f.take(video(head(2), 1, 0, {1, 11})));
    REQUIRE(pixels.shown.size() == 2);
    CHECK(pixels.shown[1].rgba == mixed(head(2), kFirst, kSecond, {1, 11}));
}

TEST_CASE("surface follower: a record out of order never takes the picture back, and only a beginning goes on from there") {
    MemoryPicture pixels;
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    f.take(exact(head(3), kThird));
    CHECK_FALSE(f.take(exact(head(2), kSecond, {0, 1})));
    CHECK_FALSE(f.take(exact(head(4), kSecond, {2})));
    CHECK(pixels.shown.size() == 2);
    CHECK(pixels.shown.back().rgba == kThird);
    CHECK(f.take(exact(beginning(head(5)), kSecond)));
    REQUIRE(pixels.shown.size() == 3);
    CHECK(pixels.shown.back().rgba == kSecond);
}

TEST_CASE("surface follower: a video picture that builds on a missing one is left out, and the last good picture stays") {
    MemoryPicture pixels([](const Video&) { return Decoded{kWidth, kSecond.data()}; });
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    f.take(video(head(2), 1, 0, {0}));
    // The second never comes: the third builds on it.
    CHECK_FALSE(f.take(video(head(4), 3, 2, {1})));
    CHECK_FALSE(f.take(exact(head(5), kThird, {2})));
    CHECK(pixels.shown.size() == 2);
    CHECK(f.take(video(beginning(head(6)), 4, 0, all_squares(head(6)))));
    REQUIRE(pixels.shown.size() == 3);
    CHECK(pixels.shown.back().rgba == kSecond);
}

TEST_CASE("surface follower: a decoder that fails leaves the last good picture") {
    bool works = true;
    MemoryPicture pixels([&](const Video&) { return works ? std::optional(Decoded{kWidth, kSecond.data()}) : std::nullopt; });
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    works = false;
    CHECK_FALSE(f.take(video(head(2), 1, 0, {0})));
    works = true;
    CHECK_FALSE(f.take(video(head(3), 2, 1, {0})));
    CHECK(pixels.shown.size() == 1);
    CHECK(f.take(video(beginning(head(4)), 3, 0, all_squares(head(4)))));
    CHECK(pixels.shown.back().rgba == kSecond);
}

TEST_CASE("surface follower: a picture that cannot be shown leaves the last good one") {
    MemoryPicture pixels;
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    pixels.works = false;
    CHECK_FALSE(f.take(exact(head(2), kSecond, {0})));
    pixels.works = true;
    CHECK_FALSE(f.take(exact(head(3), kThird, {1})));
    CHECK(pixels.shown.size() == 1);
    CHECK(f.take(exact(beginning(head(4)), kThird)));
    CHECK(pixels.shown.back().rgba == kThird);
}

TEST_CASE("surface follower: nothing shows before the first beginning, and bytes that are no record lose the way") {
    MemoryPicture pixels;
    Follower f(pixels);
    CHECK_FALSE(f.take(exact(head(1), kFirst)));
    CHECK(pixels.shown.empty());
    CHECK(f.take(exact(beginning(head(2)), kFirst)));
    std::vector<std::byte> cut = exact(head(3), kSecond);
    cut.pop_back();
    CHECK_FALSE(f.take(cut));
    CHECK_FALSE(f.take(exact(head(4), kSecond)));
    CHECK(pixels.shown.size() == 1);
}

TEST_CASE("surface follower: a beginning leaves out what was not shown yet, as the rest of it may have been dropped") {
    MemoryPicture pixels;
    Follower f(pixels);
    f.take(exact(beginning(head(1)), kFirst));
    f.take(exact(more_comes(head(2)), kSecond, {0, 1}));
    CHECK(f.take(exact(beginning(with_gaps(head(9))), kThird, {0})));
    CHECK(pixels.shown.size() == 1);
    CHECK(f.take(exact(head(9), kThird)));
    REQUIRE(pixels.shown.size() == 2);
    CHECK(pixels.shown.back().rgba == kThird);
}
