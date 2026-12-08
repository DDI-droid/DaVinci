// The packed encoding pen samples and outline points share.
#include <doctest/doctest.h>

#include <cmath>
#include <cstring>
#include <random>

#include "davinci/lib/freehand.hpp"
#include "davinci/lib/ink.hpp"

using namespace dv;
using namespace dv::ink;

namespace {

constexpr float Sample::* kField[pack::kFields] = {&Sample::x, &Sample::y, &Sample::pressure, &Sample::t, &Sample::altitude, &Sample::azimuth, &Sample::roll};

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

pack::State stream(uint8_t fields, float zoom) {
    pack::State s;
    s.fields = fields;
    s.position = pack::position_step(zoom);
    return s;
}

std::vector<std::byte> packed(pack::State s, uint32_t lane, std::span<const Sample> records) {
    std::vector<std::byte> out;
    pack::begin(out, s);
    pack::append(out, s, lane, records);
    return out;
}

void check_within_half_step(std::span<const Sample> in, std::span<const Sample> out, const pack::State& s) {
    REQUIRE(in.size() == out.size());
    Sample defaults;
    for (uint32_t f = 0; f < pack::kFields; ++f) {
        float step = pack::step_of(f, s.position);
        for (size_t i = 0; i < in.size(); ++i) {
            float want = in[i].*kField[f], got = out[i].*kField[f];
            if (!(s.fields & (1u << f))) {
                CHECK(got == defaults.*kField[f]);
                continue;
            }
            CHECK(std::fabs(got - want) <= step / 2 + std::fabs(want) * 2.4e-7f);
        }
    }
}

} // namespace

TEST_CASE("ink codec: every field comes back within half its step, for each field set and zoom") {
    std::vector<Sample> in = stroke(517, 1);
    for (uint8_t fields : {uint8_t(pack::kPoint), uint8_t(pack::kPen), uint8_t(pack::kPen | pack::kAltitude | pack::kAzimuth), uint8_t(0x7F)})
        for (float zoom : {1.f, 2.f, 0.37f, 8.f}) {
            pack::State s = stream(fields, zoom);
            pack::Lanes lanes;
            pack::State end;
            REQUIRE(pack::unpack(packed(s, 0, in), lanes, &end));
            check_within_half_step(in, lanes[0], s);
            CHECK(end.lanes[0].count == in.size());
            for (size_t i = 0; i < in.size(); i += 37) {
                Sample k = pack::kept(in[i], s);
                CHECK(k.x == lanes[0][i].x);
                CHECK(k.t == lanes[0][i].t);
            }
        }
}

TEST_CASE("ink codec: positions are kept to 1/64 point at the zoom a stroke is drawn at; other steps are fixed") {
    CHECK(pack::position_step(1) == 1.f / 64);
    CHECK(pack::position_step(2) == 1.f / 128);
    CHECK(pack::position_step(0) == 1.f / 64);
    CHECK(pack::position_step(NAN) == 1.f / 64);
    CHECK(pack::step_of(2, 1) == 1.f / 1024);
    CHECK(pack::step_of(3, 1) == 0.01f);
    CHECK(pack::step_of(4, 1) == 1.f / 2048);
    CHECK(pack::step_of(6, 1) == 1.f / 2048);
}

TEST_CASE("ink codec: blocks added later leave the old bytes a prefix, lane by lane") {
    std::vector<Sample> in = stroke(80, 2);
    std::span<const Sample> all(in);
    pack::State whole = stream(pack::kPen, 1), grown = whole;
    std::vector<std::byte> at_once = packed(whole, 0, all), bytes;
    pack::begin(bytes, grown);
    std::vector<std::vector<std::byte>> versions;
    for (size_t at = 0; at < in.size(); at += pack::kBlock) {
        pack::append(bytes, grown, 0, all.subspan(at, std::min<size_t>(pack::kBlock, in.size() - at)));
        versions.push_back(bytes);
    }
    CHECK(bytes == at_once);
    for (size_t k = 1; k < versions.size(); ++k) CHECK(std::equal(versions[k - 1].begin(), versions[k - 1].end(), versions[k].begin()));

    pack::State lanes_state = stream(pack::kPoint, 1);
    std::vector<std::byte> mixed;
    pack::begin(mixed, lanes_state);
    for (uint32_t round = 0; round < 3; ++round)
        for (uint32_t lane = 0; lane < pack::kLanes; ++lane) pack::append(mixed, lanes_state, lane, all.subspan(round * 20 + lane * 5, 5));
    pack::Lanes back;
    REQUIRE(pack::unpack(mixed, back));
    for (uint32_t lane = 0; lane < pack::kLanes; ++lane) {
        REQUIRE(back[lane].size() == 15);
        for (uint32_t round = 0; round < 3; ++round)
            for (uint32_t i = 0; i < 5; ++i) CHECK(std::fabs(back[lane][round * 5 + i].x - in[round * 20 + lane * 5 + i].x) <= 1.f / 128 + 1e-4f);
    }
}

TEST_CASE("ink codec: bytes that are not a whole stream are refused or read short, never past their end") {
    std::vector<Sample> in = stroke(200, 3);
    std::vector<std::byte> good = packed(stream(pack::kPen | pack::kAltitude | pack::kAzimuth | pack::kRoll, 1.5f), 0, in);
    pack::Lanes lanes;
    size_t refused = 0;
    for (size_t n = 0; n < good.size(); ++n) {
        std::vector<std::byte> cut(good.begin(), good.begin() + long(n));
        if (!pack::unpack(cut, lanes)) ++refused;
        else CHECK(lanes[0].size() < in.size());
    }
    CHECK(refused > good.size() / 2);
    std::mt19937 rng(4);
    for (int k = 0; k < 2000; ++k) {
        std::vector<std::byte> junk(1 + rng() % 300);
        for (std::byte& b : junk) b = std::byte(rng());
        pack::unpack(junk, lanes);
    }
    std::vector<std::byte> bad_step = good;
    float zero = 0;
    std::memcpy(bad_step.data() + 1, &zero, 4);
    CHECK(!pack::unpack(bad_step, lanes));
    std::vector<std::byte> bad_lane = good;
    bad_lane[5] = std::byte(0x40);
    CHECK(!pack::unpack(bad_lane, lanes));
}

TEST_CASE("ink codec: synthetic samples and outline points pack small") {
    size_t samples = 0, sample_bytes = 0, points = 0, point_bytes = 0;
    for (uint32_t k = 0; k < 40; ++k) {
        std::vector<Sample> in = stroke(30 + k * 7, 10 + k);
        samples += in.size();
        sample_bytes += packed(stream(pack::kPen, 1), 0, in).size();
        std::vector<Vec3> pts;
        for (const Sample& s : in) pts.push_back({s.x, s.y, s.pressure});
        freehand::Options o;
        o.size = 4;
        o.last = true;
        std::vector<Sample> poly;
        for (const Vec2& p : freehand::outline(pts, o)) poly.push_back({p.x, p.y});
        points += poly.size();
        point_bytes += packed(stream(pack::kPoint, 1), 2, poly).size();
    }
    CHECK(double(sample_bytes) / double(samples) < 4.5);
    CHECK(double(point_bytes) / double(points) < 3.0);
}
