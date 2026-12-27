// The records that take a node's picture to an iPad: squares packed and unpacked bit by bit, records written, read and refused.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string>

#include "davinci/lib/surface_stream.hpp"

using namespace dv;
using namespace dv::surface;

namespace {

struct Pixels {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
    size_t stride() const { return size_t(width) * kPixelBytes; }
    const uint8_t* at(uint32_t x, uint32_t y) const { return rgba.data() + y * stride() + size_t(x) * kPixelBytes; }
};

using Paint = std::function<uint32_t(uint32_t x, uint32_t y)>;

constexpr uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }

Pixels painted(uint32_t width, uint32_t height, const Paint& paint) {
    Pixels p{width, height, std::vector<uint8_t>(size_t(width) * height * kPixelBytes)};
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t v = paint(x, y);
            std::memcpy(p.rgba.data() + y * p.stride() + size_t(x) * kPixelBytes, &v, sizeof(v));
        }
    return p;
}

Paint noise(uint32_t seed) {
    auto rng = std::make_shared<std::mt19937>(seed);
    return [rng](uint32_t, uint32_t) { return uint32_t((*rng)()); };
}

// Dark strokes on white with grey edges, as text looks once drawn.
uint32_t text_like(uint32_t x, uint32_t y) {
    const uint32_t row = y % 20, column = (x * 7 + y / 20 * 13) % 23;
    if (row > 13 || column > 9) return rgba(255, 255, 255, 255);
    const uint32_t v = column == 0 || column == 9 ? 128 + row * 5 : row % 7 == 0 || column < 3 ? 20 : 255;
    return rgba(v, v, v, 255);
}

uint32_t shaded(uint32_t x, uint32_t y) { return rgba(x * 2 + y / 3, 90 + y, 255 - x, 255); }

std::vector<std::byte> packed_square(const Pixels& p, uint32_t index) {
    const Area a = square_area(p.width, p.height, index);
    std::vector<std::byte> out;
    pack(p.at(a.x, a.y), p.stride(), a.width, a.height, out);
    return out;
}

// Every square packed on its own and put back into an empty picture.
Pixels round_trip(const Pixels& p, size_t* bytes = nullptr) {
    Pixels back{p.width, p.height, std::vector<uint8_t>(p.rgba.size(), 0xCD)};
    for (uint32_t i = 0; i < square_count(p.width, p.height); ++i) {
        const Area a = square_area(p.width, p.height, i);
        const std::vector<std::byte> packed = packed_square(p, i);
        CHECK(packed.size() <= size_t(a.width) * a.height * kPixelBytes);
        REQUIRE(unpack(packed, a.width, a.height, back.rgba.data() + a.y * back.stride() + size_t(a.x) * kPixelBytes, back.stride()));
        if (bytes) *bytes += packed.size();
    }
    return back;
}

Head some_head() {
    Head h;
    h.begins = true;
    h.step = 123456789;
    h.surface.number = 7;
    h.surface.width = 200;
    h.surface.height = 130;
    h.surface.min = {-50, -32.5f};
    h.surface.max = {50, 32.5f};
    return h;
}

bool same(const Head& a, const Head& b) {
    const Surface &s = a.surface, &t = b.surface;
    return a.begins == b.begins && a.whole == b.whole && a.last == b.last && a.step == b.step && s.number == t.number && s.width == t.width && s.height == t.height &&
           s.min.x == t.min.x && s.min.y == t.min.y && s.max.x == t.max.x && s.max.y == t.max.y && s.turn.x == t.turn.x && s.turn.y == t.turn.y &&
           s.turn.z == t.turn.z && s.turn.w == t.turn.w && s.alpha == t.alpha && s.colours == t.colours;
}

std::vector<std::byte> bytes_of(size_t n, uint8_t first) {
    std::vector<std::byte> out(n);
    for (size_t i = 0; i < n; ++i) out[i] = std::byte(uint8_t(first + i));
    return out;
}

bool same(std::span<const std::byte> a, std::span<const std::byte> b) { return std::equal(a.begin(), a.end(), b.begin(), b.end()); }

Record video(uint32_t number, uint32_t after, bool begins = false) {
    Record r;
    r.kind = Kind::Video;
    r.head.begins = begins;
    r.video.number = number;
    r.video.after = after;
    return r;
}

} // namespace

TEST_CASE("surface: a picture's squares cover it once, the last of a row and a column cut to it") {
    CHECK(square_count(1920, 1080) == 30 * 17);
    CHECK(square_count(64, 64) == 1);
    CHECK(square_count(65, 1) == 2);
    std::vector<uint8_t> covered(size_t(200) * 130);
    for (uint32_t i = 0; i < square_count(200, 130); ++i) {
        const Area a = square_area(200, 130, i);
        for (uint32_t y = a.y; y < a.y + a.height; ++y)
            for (uint32_t x = a.x; x < a.x + a.width; ++x) ++covered[size_t(y) * 200 + x];
    }
    CHECK(std::all_of(covered.begin(), covered.end(), [](uint8_t n) { return n == 1; }));
}

TEST_CASE("surface: squares come back bit by bit, whatever is drawn in them") {
    const std::pair<const char*, Paint> pictures[] = {
        {"one colour", [](uint32_t, uint32_t) { return rgba(12, 34, 56, 255); }},
        {"nothing", [](uint32_t, uint32_t) { return 0u; }},
        {"opaque black", [](uint32_t, uint32_t) { return rgba(0, 0, 0, 255); }},
        {"text", text_like},
        {"shaded", shaded},
        {"transparent edges", [](uint32_t x, uint32_t y) { return rgba(x, x / 2, y, x + y > 255 ? 255 : x + y); }},
        {"two colours in turns", [](uint32_t x, uint32_t y) { return (x + y) % 2 ? rgba(1, 2, 3, 4) : rgba(200, 100, 50, 255); }},
        {"small steps", [](uint32_t x, uint32_t y) { return rgba(x % 3 + 254, y % 3, 255 - x % 2, 255); }},
        {"noise", noise(1)},
    };
    for (const auto& [name, paint] : pictures) {
        INFO(std::string(name));
        const Pixels p = painted(200, 130, paint);
        CHECK(round_trip(p).rgba == p.rgba);
    }
}

TEST_CASE("surface: a square of one colour takes few bytes, and noise no more than its pixels") {
    const Pixels plain = painted(kSquare, kSquare, [](uint32_t, uint32_t) { return rgba(12, 34, 56, 255); });
    CHECK(packed_square(plain, 0).size() < 80);
    const Pixels noisy = painted(kSquare, kSquare, noise(2));
    CHECK(packed_square(noisy, 0).size() == size_t(kSquare) * kSquare * kPixelBytes);
}

TEST_CASE("surface: packing appends, so many squares share one buffer") {
    const Pixels p = painted(kSquare, kSquare, text_like);
    std::vector<std::byte> out = bytes_of(3, 1);
    pack(p.at(0, 0), p.stride(), kSquare, kSquare, out);
    CHECK(same(std::span(out).first(3), bytes_of(3, 1)));
    CHECK(same(std::span(out).subspan(3), packed_square(p, 0)));
}

TEST_CASE("surface: bytes that are not a square's are refused and write nothing outside it") {
    const Pixels p = painted(kSquare, kSquare, text_like);
    const std::vector<std::byte> good = packed_square(p, 0);
    std::vector<uint8_t> room(size_t(kSquare) * kSquare * kPixelBytes + 1, 0xEE);
    auto reads = [&](std::span<const std::byte> bytes) { return unpack(bytes, kSquare, kSquare, room.data(), size_t(kSquare) * kPixelBytes); };
    CHECK(reads(good));
    CHECK_FALSE(reads(std::span(good).first(good.size() - 1)));
    CHECK_FALSE(reads({}));
    std::vector<std::byte> longer = good;
    longer.push_back(std::byte(0));
    CHECK_FALSE(reads(longer));
    std::mt19937 rng(3);
    for (int i = 0; i < 2000; ++i) {
        std::vector<std::byte> broken = good;
        for (int k = 0; k < 4; ++k) broken[rng() % broken.size()] = std::byte(uint8_t(rng()));
        reads(broken);
    }
    CHECK(room.back() == 0xEE);
}

TEST_CASE("surface: a record of squares reads back as it was written") {
    Head h = some_head();
    h.whole = true;
    h.surface.alpha = true;
    h.surface.turn = {0.5f, 0.5f, 0.5f, 0.5f};
    h.surface.colours = Colours::Srgb;
    const std::vector<std::byte> a = bytes_of(300, 1), b = bytes_of(1, 9);
    const Square squares[] = {{11, a}, {0, b}};
    const std::vector<std::byte> bytes = write_squares(h, squares);
    const std::optional<Record> r = read(bytes);
    REQUIRE(r);
    CHECK(r->kind == Kind::Squares);
    CHECK(same(r->head, h));
    REQUIRE(r->squares.size() == 2);
    CHECK(r->squares[0].index == 11);
    CHECK(same(r->squares[0].packed, a));
    CHECK(r->squares[1].index == 0);
    CHECK(same(r->squares[1].packed, b));
}

TEST_CASE("surface: a record of video reads back as it was written") {
    Head h = some_head();
    h.last = true;
    const std::vector<std::byte> hevc = bytes_of(5000, 3);
    const std::vector<std::byte> bytes = write_video(h, {42, 40, {0, 5, 11}, hevc});
    const std::optional<Record> r = read(bytes);
    REQUIRE(r);
    CHECK(r->kind == Kind::Video);
    CHECK(same(r->head, h));
    CHECK(r->video.number == 42);
    CHECK(r->video.after == 40);
    CHECK(r->video.squares == std::vector<uint32_t>{0, 5, 11});
    CHECK(same(r->video.hevc, hevc));
    CHECK(bytes.size() - hevc.size() < 48);
}

TEST_CASE("surface: a record that is cut, too long or of an impossible surface is refused") {
    const std::vector<std::byte> pixels = bytes_of(40, 1);
    const Square square[] = {{3, pixels}};
    const std::vector<std::byte> good[] = {write_squares(some_head(), square), write_video(some_head(), {2, 1, {1}, pixels})};
    for (const std::vector<std::byte>& g : good) {
        REQUIRE(read(g));
        for (size_t n = 0; n < g.size(); ++n) CHECK_FALSE(read(std::span(g).first(n)));
        std::vector<std::byte> longer = g;
        longer.push_back(std::byte(0));
        CHECK_FALSE(read(longer));
    }
    auto refused = [&](const std::function<void(Surface&)>& change) {
        Head h = some_head();
        change(h.surface);
        return !read(write_squares(h, {}));
    };
    CHECK_FALSE(refused([](Surface&) {}));
    CHECK(refused([](Surface& s) { s.width = 0; }));
    CHECK(refused([](Surface& s) { s.height = kMaxSide + 1; }));
    CHECK(refused([](Surface& s) { s.max.x = s.min.x; }));
    CHECK(refused([](Surface& s) { s.min.y = NAN; }));
    const Square outside[] = {{square_count(200, 130), pixels}};
    CHECK_FALSE(read(write_squares(some_head(), outside)));
    CHECK_FALSE(read(write_video(some_head(), {3, 3, {}, pixels})));
    CHECK_FALSE(read(write_video(some_head(), {3, 2, {}, {}})));
}

TEST_CASE("surface: a reader starts at a beginning, and leaves out a video picture that builds on one it never got") {
    Place place;
    CHECK(place.needs_beginning());
    CHECK_FALSE(place.take(video(4, 3)));
    CHECK(place.take(video(5, 0, true)));
    CHECK_FALSE(place.needs_beginning());
    CHECK(place.take(video(6, 5)));
    CHECK(place.take(Record{}));
    // 7 is lost: 8 builds on it, 9 was made without it.
    CHECK_FALSE(place.take(video(8, 7)));
    CHECK(place.take(video(9, 6)));
    CHECK(place.take(video(10, 9)));
    place.lose();
    CHECK(place.needs_beginning());
    CHECK_FALSE(place.take(video(11, 10)));
    CHECK_FALSE(place.take(Record{}));
    Record begins;
    begins.head.begins = true;
    CHECK(place.take(begins));
    CHECK_FALSE(place.take(video(12, 11)));
    CHECK(place.take(video(13, 0)));
}

TEST_CASE("surface: how fast squares are packed and unpacked") {
    const std::pair<const char*, Paint> pictures[] = {{"text", text_like}, {"shaded", shaded}, {"noise", noise(4)}};
    for (const auto& [name, paint] : pictures) {
        const Pixels p = painted(1920, 1080, paint);
        const uint32_t count = square_count(p.width, p.height);
        using Clock = std::chrono::steady_clock;
        std::vector<std::vector<std::byte>> packed(count);
        const Clock::time_point start = Clock::now();
        for (uint32_t i = 0; i < count; ++i) packed[i] = packed_square(p, i);
        const Clock::time_point between = Clock::now();
        std::vector<uint8_t> out(size_t(kSquare) * kSquare * kPixelBytes);
        size_t bytes = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const Area a = square_area(p.width, p.height, i);
            CHECK(unpack(packed[i], a.width, a.height, out.data(), size_t(kSquare) * kPixelBytes));
            bytes += packed[i].size();
        }
        const std::chrono::duration<double, std::milli> packing = between - start, unpacking = Clock::now() - between;
        std::printf("squares of 1920x1080, %s: packed in %.2f ms, unpacked in %.2f ms, %zu bytes of %zu\n", name, packing.count(), unpacking.count(), bytes,
                    p.rgba.size());
    }
}
