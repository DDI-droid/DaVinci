#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "src/stream/nvenc.hpp"
#include "stage.hpp"

// The whole way on an NVIDIA GPU: drawn by Vulkan, encoded by NVENC from the GPU's memory, and decoded by FFmpeg.
using namespace dv;
using namespace streamtest;
using surface::Kind;
using surface::Record;

namespace {

constexpr float kWidth = 1280, kHeight = 720;
// The video's loss, against what was drawn: above this a picture looks the same while it moves.
constexpr double kGoodPsnr = 35;

// NVENC on the GPU that draws, or null where there is none and there need not be.
std::unique_ptr<stream::Encoders> nvenc() {
    if (!device()) return nullptr;
    std::string why;
    std::unique_ptr<stream::Encoders> e = stream::open_nvenc(device()->uuid(), &why);
    if (!e && env_on("DV_REQUIRE_NVENC")) FAIL("no NVENC: " << why);
    if (!e) MESSAGE("NVENC tests skipped: " << why);
    return e;
}

// Something of every kind of change: a large rectangle that moves and changes its colour, over a ground that stays.
Spot scene(int step, float alpha = 1) {
    const float x = -500 + 7 * float(step % 100), y = -250 + 3 * float(step % 80), level = 0.25f + 0.75f * float(step % 30) / 30;
    Spot s;
    s.ground = {0.1f * alpha, 0.3f * alpha, 0.5f * alpha, alpha};
    s.rect = {x, y, x + 320, y + 240};
    s.colour = {0.8f * level, 0.6f * level, 0.2f, 1};
    return s;
}

// What FFmpeg makes of these pictures, in order; it undoes BT.601, which NVENC turns RGB into.
std::vector<Raw> decoded(const std::vector<std::vector<std::byte>>& pictures, uint32_t width, uint32_t height) {
    const std::string file = "nvenc_test.hevc";
    std::FILE* f = std::fopen(file.c_str(), "wb");
    REQUIRE(f);
    for (const auto& p : pictures) REQUIRE(std::fwrite(p.data(), 1, p.size(), f) == p.size());
    std::fclose(f);
    const std::string command = "ffmpeg -nostdin -loglevel warning -i " + file +
                                " -fps_mode passthrough -vf scale=in_color_matrix=bt601:in_range=tv:out_range=pc -pix_fmt rgba -f rawvideo -";
    std::FILE* pipe = popen(command.c_str(), "r");
    REQUIRE(pipe);
    std::vector<Raw> out;
    for (;;) {
        Raw raw{width, std::vector<uint8_t>(size_t(width) * height * surface::kPixelBytes)};
        if (std::fread(raw.rgba.data(), 1, raw.rgba.size(), pipe) != raw.rgba.size()) break;
        out.push_back(std::move(raw));
    }
    CHECK(pclose(pipe) == 0);
    return out;
}

// The stream's video pictures by their numbers, those a reader can use, decoded together as one video.
std::map<uint32_t, Raw> film(Stream& s, const std::vector<size_t>& dropped, uint32_t width, uint32_t height) {
    std::vector<uint32_t> numbers;
    std::vector<std::vector<std::byte>> pictures;
    surface::Place place;
    for (size_t i = 0; i < s.puts.size(); ++i) {
        if (std::find(dropped.begin(), dropped.end(), i) != dropped.end()) continue;
        const std::optional<Record> r = surface::read(s.puts[i].bytes);
        REQUIRE(r);
        CHECK(place.take(*r));
        if (r->kind != Kind::Video) continue;
        numbers.push_back(r->video.number);
        pictures.emplace_back(r->video.hevc.begin(), r->video.hevc.end());
    }
    std::vector<Raw> frames = decoded(pictures, width, height);
    REQUIRE(frames.size() == numbers.size());
    std::map<uint32_t, Raw> out;
    for (size_t i = 0; i < frames.size(); ++i) out[numbers[i]] = std::move(frames[i]);
    return out;
}

double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    REQUIRE(a.size() == b.size());
    double sum = 0;
    size_t n = 0;
    for (size_t i = 0; i < a.size(); ++i)
        if (i % surface::kPixelBytes != 3) {
            const double d = double(a[i]) - double(b[i]);
            sum += d * d;
            ++n;
        }
    return sum == 0 ? 99 : 10 * std::log10(255.0 * 255.0 * double(n) / sum);
}

double at_share(std::vector<double> v, double share) {
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(double(v.size()) * share))];
}

// An entity that fills the view and moves; what it looked like is kept for some steps.
struct Movie {
    explicit Movie(stream::Encoders* encoders) : s(encoders, {kWidth, kHeight}), id(s.spot({}, {kWidth, kHeight}, scene(0))) {
        s.w->set(id, PictureStream{.encoder = true});
    }
    void go(int steps, float alpha = 1) {
        for (int i = 0; i < steps; ++i) {
            s.w->set(id, scene(at, alpha));
            changed[s.w->step_number()] = Clock::now();
            s.step();
            if (++at % 10 == 0) kept[s.stream(id).puts.back().step] = s.pixels(id);
        }
    }
    // Follows the stream without those records, and compares every picture that was kept.
    double worst(const std::vector<size_t>& dropped = {}) {
        Stream& stream = s.stream(id);
        // The video is a little larger than the surface, by the sizes videos come in.
        const std::map<uint32_t, Raw> video = film(stream, dropped, 1280, 768);
        Follower f([&](const surface::Video& v) { return &video.at(v.number); });
        double least = 99;
        size_t next = 0;
        for (const auto& [step, pixels] : kept) {
            for (; next < dropped.size() && stream.puts[dropped[next]].step <= step; ++next) {
                f.follow(stream, stream.puts[dropped[next]].step - 1);
                f.lose_next();
            }
            f.follow(stream, step);
            least = std::min(least, psnr(f.shown().rgba, pixels));
        }
        f.follow(stream);
        CHECK(f.unusable() == 0);
        CHECK(f.exact());
        CHECK(f.shown().rgba == s.pixels(id));
        return least;
    }

    Stage s;
    Id id;
    int at = 0;
    std::map<uint64_t, std::vector<uint8_t>> kept;
    std::map<uint64_t, Clock::time_point> changed;
};

} // namespace

TEST_CASE("nvenc: a beginning and 300 pictures, decoded by FFmpeg as they were drawn, and exact at the end") {
    const std::unique_ptr<stream::Encoders> encoders = nvenc();
    if (!encoders) return;
    Movie m(encoders.get());
    m.go(300);
    Stream& stream = m.s.stream(m.id);
    std::vector<double> took, sizes;
    size_t beginnings = 0;
    for (const Stream::Put& p : stream.puts) {
        const std::optional<Record> r = surface::read(p.bytes);
        REQUIRE(r);
        beginnings += r->head.begins;
        if (r->kind != Kind::Video) continue;
        sizes.push_back(double(p.bytes.size()));
        took.push_back(std::chrono::duration<double, std::milli>(p.at - m.changed.at(p.step)).count());
    }
    CHECK(sizes.size() >= 298);
    CHECK(beginnings == 1);
    m.s.step(20);
    const double worst = m.worst();
    CHECK(worst > kGoodPsnr);
    MESSAGE("1280x720 on " << device()->description() << ": from change to record " << at_share(took, 0.5) << " ms (median), " << at_share(took, 0.95)
                           << " ms (95%); " << at_share(sizes, 0.5) << " bytes a picture (median), " << at_share(sizes, 1) << " (most); worst PSNR " << worst
                           << " dB");
}

TEST_CASE("nvenc: after a lost picture the next ones build on one that arrived, and come out right") {
    const std::unique_ptr<stream::Encoders> encoders = nvenc();
    if (!encoders) return;
    Movie m(encoders.get());
    m.go(30);
    Stream& stream = m.s.stream(m.id);
    const size_t dropped = stream.puts.size();
    m.go(1);
    stream.lost.push_back(dropped + 1);
    m.go(1);
    const std::optional<Record> lost = surface::read(stream.puts[dropped].bytes);
    REQUIRE(lost);
    REQUIRE(lost->kind == Kind::Video);
    std::optional<Record> next;
    for (size_t i = dropped + 1; i < stream.puts.size() && (!next || next->kind != Kind::Video); ++i) next = surface::read(stream.puts[i].bytes);
    REQUIRE(next);
    REQUIRE(next->kind == Kind::Video);
    CHECK_FALSE(next->head.begins);
    CHECK(next->video.after == lost->video.number - 1);
    CHECK(next->video.hevc.size() < 4 * lost->video.hevc.size());
    m.go(28);
    m.s.step(20);
    CHECK(m.worst({dropped}) > kGoodPsnr);
}

TEST_CASE("nvenc: a surface with transparency has a video with it") {
    const std::unique_ptr<stream::Encoders> encoders = nvenc();
    if (!encoders) return;
    Movie m(encoders.get());
    m.go(20, 0.5f);
    const std::vector<Record> sent = m.s.records(m.id);
    CHECK(std::count_if(sent.begin(), sent.end(), [](const Record& r) { return r.kind == Kind::Video; }) >= 18);
    CHECK(sent.back().head.surface.alpha);
}
