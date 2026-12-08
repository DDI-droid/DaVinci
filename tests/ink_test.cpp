// The packed encoding of growing lists, with ink's sample and point schemas and a schema of its own.
#include <doctest/doctest.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <random>

#include "davinci/lib/freehand.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/packed.hpp"

using namespace dv;
using ink::Sample;

namespace {

constexpr float Sample::* kField[] = {&Sample::x, &Sample::y, &Sample::pressure, &Sample::t, &Sample::altitude, &Sample::azimuth, &Sample::roll};
constexpr uint32_t kSampleFields = 7;

// A synthetic 240 Hz stroke: a curving path at a varying speed, sensor noise on every field.
std::vector<Sample> stroke(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<float> noise(0, 1);
    std::vector<Sample> out;
    float x = 300, y = -120, heading = 0.3f;
    for (size_t i = 0; i < n; ++i) {
        float t = float(i) / 240.f, speed = 40 + 400 * std::sin(3.14159f * float(i) / float(n));
        heading += 0.02f * std::sin(9 * t);
        x += speed / 240.f * std::cos(heading);
        y += speed / 240.f * std::sin(heading);
        out.push_back({x + 0.03f * noise(rng), y + 0.03f * noise(rng), 0.4f + 0.2f * std::sin(2 * t) + 0.005f * noise(rng), 1000 * t + 0.02f * noise(rng),
                       0.9f + 0.05f * std::sin(t) + 0.002f * noise(rng), 2.f + 0.1f * std::sin(0.7f * t) + 0.003f * noise(rng), 0.5f + 0.003f * noise(rng)});
    }
    return out;
}

packed::State stream(uint8_t fields, float zoom) {
    packed::State s;
    s.fields = fields;
    s.step = ink::position_step(zoom);
    return s;
}

std::vector<std::byte> pack_samples(packed::State s, std::span<const Sample> records, uint32_t lane = 0) {
    std::vector<std::byte> out;
    packed::begin(out, s);
    REQUIRE(packed::append(out, s, ink::sample_schema(), lane, records));
    return out;
}

float step_of(uint32_t f, const packed::State& s) {
    float own = ink::sample_schema().fields[f].step;
    return own > 0 ? own : s.step;
}

void check_within_half_step(std::span<const Sample> in, std::span<const Sample> out, const packed::State& s) {
    REQUIRE(in.size() == out.size());
    Sample blank;
    for (uint32_t f = 0; f < kSampleFields; ++f)
        for (size_t i = 0; i < in.size(); ++i) {
            float want = in[i].*kField[f], got = out[i].*kField[f];
            if (!(s.fields & (1u << f))) CHECK(got == blank.*kField[f]);
            else CHECK(std::fabs(got - want) <= step_of(f, s) / 2 + std::fabs(want) * 2.4e-7f);
        }
}

struct Plot {
    float when, level;
};

} // namespace

TEST_CASE("packed: every field comes back within half its step, for each field set and zoom") {
    std::vector<Sample> in = stroke(517, 1);
    for (uint8_t fields : {uint8_t(ink::kPointFields), uint8_t(ink::kPenFields), uint8_t(ink::kPenFields | ink::kAltitude | ink::kAzimuth), uint8_t(0x7F)})
        for (float zoom : {1.f, 2.f, 0.37f, 8.f}) {
            packed::State s = stream(fields, zoom), end;
            std::vector<Sample> lanes[packed::kLanes];
            REQUIRE(packed::unpack(pack_samples(s, in), ink::sample_schema(), lanes, &end));
            check_within_half_step(in, lanes[0], s);
            CHECK(end.lanes[0].count == in.size());
            for (size_t i = 0; i < in.size(); i += 37) {
                bool ok;
                Sample k = packed::kept(ink::sample_schema(), s, in[i], ok);
                REQUIRE(ok);
                CHECK(k.x == lanes[0][i].x);
                CHECK(k.t == lanes[0][i].t);
            }
        }
}

TEST_CASE("packed: any record layout works through a schema of its own") {
    packed::Schema plot = packed::schema_of<Plot>({{offsetof(Plot, when), 0.5f}, {offsetof(Plot, level), 0}});
    std::vector<Plot> in;
    for (int i = 0; i < 100; ++i) in.push_back({float(i) * 16.7f, std::sin(float(i) * 0.1f) * 50});
    packed::State s;
    s.fields = 3;
    s.step = 1.f / 256;
    std::vector<std::byte> bytes;
    packed::begin(bytes, s);
    REQUIRE(packed::append(bytes, s, plot, 1, std::span<const Plot>(in)));
    std::vector<Plot> lanes[packed::kLanes];
    REQUIRE(packed::unpack(bytes, plot, lanes));
    REQUIRE(lanes[1].size() == in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        CHECK(std::fabs(lanes[1][i].when - in[i].when) <= 0.25f + 1e-3f);
        CHECK(std::fabs(lanes[1][i].level - in[i].level) <= 1.f / 512 + 1e-5f);
    }
}

TEST_CASE("packed: positions are kept to 1/64 point at the zoom a stroke is drawn at, the zoom held to what a stream can carry") {
    CHECK(ink::position_step(1) == 1.f / 64);
    CHECK(ink::position_step(2) == 1.f / 128);
    CHECK(ink::position_step(0) == 1.f / 64);
    CHECK(ink::position_step(NAN) == 1.f / 64);
    for (float zoom : {1e-45f, 1e-6f, 1e6f, 1e37f, INFINITY}) {
        float step = ink::position_step(zoom);
        CHECK(step >= packed::kMinStep);
        CHECK(step <= packed::kMaxStep);
        std::vector<Sample> in = stroke(40, 3);
        packed::State s = stream(ink::kPenFields, zoom);
        std::vector<Sample> lanes[packed::kLanes];
        CHECK(packed::unpack(pack_samples(s, in), ink::sample_schema(), lanes));
        CHECK(lanes[0].size() == in.size());
    }
}

TEST_CASE("packed: values that are not finite or are too far off at their step are refused, writing nothing") {
    packed::State s = stream(ink::kPenFields, 1);
    std::vector<std::byte> bytes;
    packed::begin(bytes, s);
    size_t header = bytes.size();
    for (float bad : {NAN, INFINITY, 1e30f}) {
        std::vector<Sample> in = stroke(20, 4);
        in[7].x = bad;
        CHECK(!packed::append(bytes, s, ink::sample_schema(), 0, std::span<const Sample>(in)));
        CHECK(bytes.size() == header);
        CHECK(s.lanes[0].count == 0);
        bool ok;
        packed::kept(ink::sample_schema(), s, in[7], ok);
        CHECK(!ok);
    }
    Sample far;
    far.x = 1e5f;
    packed::State deep = stream(ink::kPenFields, 1e6f);
    bool ok;
    CHECK(packed::kept(ink::sample_schema(), deep, far, ok).x == doctest::Approx(1e5f));
    CHECK(ok);
}

TEST_CASE("packed: blocks added later leave the old bytes a prefix, lane by lane") {
    std::vector<Sample> in = stroke(80, 2);
    std::span<const Sample> all(in);
    packed::State whole = stream(ink::kPenFields, 1), grown = whole;
    std::vector<std::byte> at_once = pack_samples(whole, all), bytes;
    packed::begin(bytes, grown);
    std::vector<std::vector<std::byte>> versions;
    for (size_t at = 0; at < in.size(); at += packed::kBlock) {
        REQUIRE(packed::append(bytes, grown, ink::sample_schema(), 0, all.subspan(at, std::min<size_t>(packed::kBlock, in.size() - at))));
        versions.push_back(bytes);
    }
    CHECK(bytes == at_once);
    for (size_t k = 1; k < versions.size(); ++k) CHECK(std::equal(versions[k - 1].begin(), versions[k - 1].end(), versions[k].begin()));

    packed::State points = stream(ink::kPointFields, 1);
    std::vector<std::byte> mixed;
    packed::begin(mixed, points);
    for (uint32_t round = 0; round < 3; ++round)
        for (uint32_t lane = 0; lane < packed::kLanes; ++lane) {
            std::vector<Vec2> part;
            for (uint32_t i = 0; i < 5; ++i) part.push_back({in[round * 20 + lane * 5 + i].x, in[round * 20 + lane * 5 + i].y});
            REQUIRE(packed::append(mixed, points, ink::point_schema(), lane, std::span<const Vec2>(part)));
        }
    std::vector<Vec2> back[packed::kLanes];
    REQUIRE(packed::unpack(mixed, ink::point_schema(), back));
    for (uint32_t lane = 0; lane < packed::kLanes; ++lane) {
        REQUIRE(back[lane].size() == 15);
        for (uint32_t round = 0; round < 3; ++round)
            for (uint32_t i = 0; i < 5; ++i) CHECK(std::fabs(back[lane][round * 5 + i].x - in[round * 20 + lane * 5 + i].x) <= 1.f / 128 + 1e-4f);
    }
}

TEST_CASE("packed: bytes from a peer that are not a whole, sane stream are refused and leave nothing decoded") {
    std::vector<Sample> in = stroke(200, 3);
    std::vector<std::byte> good = pack_samples(stream(0x7F, 1.5f), in);
    std::vector<Sample> lanes[packed::kLanes];
    size_t refused = 0;
    for (size_t n = 0; n < good.size(); ++n) {
        std::vector<std::byte> cut(good.begin(), good.begin() + long(n));
        if (!packed::unpack(cut, ink::sample_schema(), lanes)) {
            ++refused;
            for (auto& l : lanes) CHECK(l.empty());
        } else {
            CHECK(lanes[0].size() < in.size());
        }
    }
    CHECK(refused > good.size() / 2);
    std::mt19937 rng(4);
    for (int k = 0; k < 2000; ++k) {
        std::vector<std::byte> junk(1 + rng() % 300);
        for (std::byte& b : junk) b = std::byte(rng());
        if (packed::unpack(junk, ink::sample_schema(), lanes))
            for (auto& l : lanes)
                for (const Sample& s : l) CHECK(std::isfinite(s.x));
    }
    auto step = [&](float v) {
        std::vector<std::byte> b = good;
        std::memcpy(b.data() + 1, &v, 4);
        return b;
    };
    std::vector<std::byte> no_fields = good;
    no_fields[0] = std::byte(0);
    CHECK(!packed::unpack(no_fields, ink::sample_schema(), lanes));
    for (float v : {0.f, -1.f, NAN, INFINITY, 3e38f, packed::kMaxStep * 2, packed::kMinStep / 2}) CHECK(!packed::unpack(step(v), ink::sample_schema(), lanes));
    std::vector<std::byte> extra_field = good;
    extra_field[0] = std::byte(0xFF);
    CHECK(!packed::unpack(extra_field, ink::sample_schema(), lanes));
    std::vector<std::byte> bad_lane = good;
    bad_lane[5] = std::byte(0x40);
    CHECK(!packed::unpack(bad_lane, ink::sample_schema(), lanes));
    std::vector<Sample> three(in.begin(), in.begin() + 3);
    std::vector<std::byte> wide = pack_samples(stream(ink::kPointFields, 1), three);
    size_t width_at = 5 + 1 + 1;
    while (uint8_t(wide[width_at - 1]) & 0x80) ++width_at;
    wide[width_at] = std::byte(57);
    CHECK(!packed::unpack(wide, ink::sample_schema(), lanes));
    std::vector<std::byte> endless(good.begin(), good.begin() + 6);
    endless.insert(endless.end(), 12, std::byte(0xFF));
    CHECK(!packed::unpack(endless, ink::sample_schema(), lanes));
    CHECK(packed::unpack(good, ink::sample_schema(), lanes, nullptr, in.size()));
    CHECK(!packed::unpack(good, ink::sample_schema(), lanes, nullptr, in.size() - 1));
}

TEST_CASE("packed: a peer stream decoding past the steps the encoder can write is refused") {
    std::vector<std::byte> bytes;
    packed::State st;
    st.fields = ink::kPointFields;
    st.step = ink::position_step(1);
    packed::begin(bytes, st);
    bytes.push_back(std::byte(0));
    for (uint64_t v = uint64_t(1) << 61;; v >>= 7) {
        if (v < 0x80) {
            bytes.push_back(std::byte(v));
            break;
        }
        bytes.push_back(std::byte((v & 0x7F) | 0x80));
    }
    bytes.push_back(std::byte(0));
    std::vector<Vec2> lanes[packed::kLanes];
    CHECK(!packed::unpack(std::span<const std::byte>(bytes), ink::point_schema(), lanes));
    for (auto& l : lanes) CHECK(l.empty());
}

TEST_CASE("packed: a live end joins only onto exactly the sealed records it follows") {
    std::vector<int> lanes[packed::kLanes] = {{1, 2}, {3}, {}, {}}, end[packed::kLanes] = {{4}, {5}, {6}, {7}};
    uint32_t follows[packed::kLanes] = {2, 1, 0, 0}, older[packed::kLanes] = {3, 1, 0, 0};
    std::vector<int> copy[packed::kLanes] = {lanes[0], lanes[1], lanes[2], lanes[3]};
    CHECK(!packed::join(copy, end, older));
    CHECK(copy[0].size() == 2);
    CHECK(packed::join(lanes, end, follows));
    CHECK(lanes[0] == std::vector<int>{1, 2, 4});
    CHECK(lanes[3] == std::vector<int>{7});
    CHECK(packed::whole_blocks(37) == 32);
}

TEST_CASE("packed: synthetic samples and outline points pack small") {
    size_t samples = 0, sample_bytes = 0, points = 0, point_bytes = 0;
    for (uint32_t k = 0; k < 40; ++k) {
        std::vector<Sample> in = stroke(30 + k * 7, 10 + k);
        samples += in.size();
        sample_bytes += pack_samples(stream(ink::kPenFields, 1), in).size();
        std::vector<Vec3> pts;
        for (const Sample& s : in) pts.push_back({s.x, s.y, s.pressure});
        freehand::Options o;
        o.size = 4;
        o.last = true;
        std::vector<Vec2> poly = freehand::outline(pts, o);
        packed::State s = stream(ink::kPointFields, 1);
        std::vector<std::byte> bytes;
        packed::begin(bytes, s);
        REQUIRE(packed::append(bytes, s, ink::point_schema(), 2, std::span<const Vec2>(poly)));
        points += poly.size();
        point_bytes += bytes.size();
    }
    CHECK(double(sample_bytes) / double(samples) < 4.5);
    CHECK(double(point_bytes) / double(points) < 3.0);
}
