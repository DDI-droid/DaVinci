#include <doctest/doctest.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "assets.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/video_file.hpp"
#include "davinci/render/description.hpp"
#include "test_world.hpp"

// The videos in tests/media last a second, show a new colour every tenth of it, and were made with ffmpeg; beside each stands what ffprobe reads there.

using namespace dv;
using video::Codec;
using video::File;
using video::Video;

namespace {

using Bytes = std::vector<std::byte>;

constexpr const char* kFiles[] = {"colours.mp4", "colours-hevc.mp4", "phone.mov"};
constexpr double kPicturesASecond = 30;

Bytes media(const std::string& name) {
    Bytes out = read_test_file(("media/" + name).c_str());
    REQUIRE(!out.empty());
    return out;
}

File read_whole(const std::string& name) {
    std::string problem;
    const std::optional<File> file = video::read(media(name), problem);
    INFO(name << " " << problem);
    REQUIRE(file);
    return *file;
}

std::string problem_of(const Bytes& bytes) {
    std::string problem;
    CHECK_FALSE(video::read(bytes, problem));
    return problem;
}

Bytes bytes_of(std::string_view text) {
    Bytes out(text.size());
    std::ranges::transform(text, out.begin(), [](char c) { return std::byte(c); });
    return out;
}

// Where a box's own bytes begin.
size_t inside(const Bytes& file, std::string_view box) {
    const Bytes name = bytes_of(box);
    const auto at = std::ranges::search(file, name).begin();
    REQUIRE(at != file.end());
    return size_t(at - file.begin()) + name.size();
}

// The file with other bytes that far into a box.
Bytes with(Bytes file, std::string_view box, size_t at, std::string_view bytes) {
    std::ranges::copy(bytes_of(bytes), file.begin() + std::ptrdiff_t(inside(file, box) + at));
    return file;
}

uint32_t number_at(const Bytes& file, size_t at) {
    uint32_t out = 0;
    for (size_t i = 0; i < 4; ++i) out = out << 8 | uint8_t(file[at + i]);
    return out;
}

void put_number(Bytes& file, size_t at, uint32_t number) {
    for (size_t i = 0; i < 4; ++i) file[at + i] = std::byte(number >> (24 - 8 * i));
}

// The quarter turns read from a track with this matrix: x goes to ax + cy, y to bx + dy.
uint32_t turns_with(int a, int b, int c, int d) {
    Bytes file = media("colours.mp4");
    const size_t matrix = inside(file, "tkhd") + 40;
    const std::pair<size_t, int> cells[] = {{0, a}, {4, b}, {12, c}, {16, d}};
    for (const auto& [at, value] : cells) put_number(file, matrix + at, uint32_t(value) << 16);
    std::string problem;
    const std::optional<File> read = video::read(file, problem);
    INFO(problem);
    REQUIRE(read);
    return read->turns;
}

// The file as cameras write it that give each place in 8 bytes; its index has to be last.
Bytes with_wide_places(Bytes file) {
    const size_t places = inside(file, "stco");
    const uint32_t count = number_at(file, places + 4);
    for (uint32_t i = 0; i < count; ++i) file.insert(file.begin() + std::ptrdiff_t(places + 8 + 8 * i), 4, std::byte{});
    std::ranges::copy(bytes_of("co64"), file.begin() + std::ptrdiff_t(places - 4));
    for (const char* box : {"co64", "stbl", "minf", "mdia", "trak", "moov"}) {
        const size_t size = inside(file, box) - 8;
        put_number(file, size, number_at(file, size) + 4 * count);
    }
    return file;
}

// One picture as ffprobe says it: when it is shown in 15360ths of a second, its bytes, its place and whether it is a key picture.
struct Probed {
    int64_t ticks = 0;
    uint32_t bytes = 0;
    uint64_t at = 0;
    bool key = false;
};

std::vector<Probed> probed(const std::string& name) {
    const Bytes text = media(name + ".csv");
    std::istringstream lines(std::string(reinterpret_cast<const char*>(text.data()), text.size()));
    std::vector<Probed> out;
    for (std::string line; std::getline(lines, line);) {
        Probed p;
        char key = 0;
        REQUIRE(std::sscanf(line.c_str(), "%" SCNd64 ",%" SCNu32 ",%" SCNu64 ",%c", &p.ticks, &p.bytes, &p.at, &key) == 4);
        p.key = key == 'K';
        out.push_back(p);
    }
    return out;
}

struct Board {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Id root = lib.open();

    Id create(const Bytes& file) { return video::create(*w, file.data(), file.size(), Placement{}, root); }
    // One whose file the clock never asks for.
    Id create_a_second(bool loop) {
        Video v;
        v.duration = 1;
        v.loop = loop;
        return w->create(root, Placement{}, v);
    }
    Video video(Id id) { return *w->get<Video>(id); }
};

bool same(const Video& a, const Video& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

} // namespace

TEST_CASE("video: each picture of a file, its place, its time and whether it is a key picture are read as ffprobe reads them") {
    for (const char* name : kFiles) {
        CAPTURE(name);
        const std::vector<Probed> expected = probed(name);
        const File file = read_whole(name);
        REQUIRE(expected.size() == 30);
        REQUIRE(file.pictures.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            CAPTURE(i);
            CHECK(file.pictures[i].at == expected[i].at);
            CHECK(file.pictures[i].bytes == expected[i].bytes);
            CHECK(file.pictures[i].key == expected[i].key);
            CHECK(file.pictures[i].from == doctest::Approx(double(expected[i].ticks) / 15360));
        }
        CHECK(file.duration == doctest::Approx(1));
        CHECK(file.width == 320);
        CHECK(file.height == 180);
    }
}

TEST_CASE("video: places in 8 bytes are read as those in 4") {
    std::string problem;
    const File narrow = read_whole("colours.mp4");
    const std::optional<File> wide = video::read(with_wide_places(media("colours.mp4")), problem);
    INFO(problem);
    REQUIRE(wide);
    REQUIRE(wide->pictures.size() == narrow.pictures.size());
    for (size_t i = 0; i < narrow.pictures.size(); ++i) CHECK(wide->pictures[i].at == narrow.pictures[i].at);
}

TEST_CASE("video: a file says its codec, what a decoder starts with, and which way up a phone was held") {
    const File h264 = read_whole("colours.mp4"), hevc = read_whole("colours-hevc.mp4"), phone = read_whole("phone.mov");
    CHECK(h264.codec == Codec::H264);
    REQUIRE(h264.sets.size() == 2);
    CHECK((uint8_t(h264.sets[0][0]) & 31) == 7);
    CHECK((uint8_t(h264.sets[1][0]) & 31) == 8);
    CHECK(h264.turns == 0);
    for (const File& f : {hevc, phone}) {
        CHECK(f.codec == Codec::Hevc);
        REQUIRE(f.sets.size() == 3);
        for (size_t i = 0; i < 3; ++i) CHECK((uint8_t(f.sets[i][0]) >> 1 & 63) == 32 + i);
    }
    CHECK(hevc.turns == 0);
    CHECK(phone.turns == 1);
    for (const File& f : {h264, hevc, phone}) CHECK(f.length_bytes == 4);
}

TEST_CASE("video: a file that is turned any way is put upright, and one that is mirrored too is turned as far") {
    CHECK(turns_with(1, 0, 0, 1) == 0);
    CHECK(turns_with(0, 1, -1, 0) == 1);
    CHECK(turns_with(-1, 0, 0, -1) == 2);
    CHECK(turns_with(0, -1, 1, 0) == 3);
    CHECK(turns_with(0, 1, 1, 0) == 1);
    CHECK(turns_with(0, -1, -1, 0) == 3);
    CHECK(turns_with(-1, 0, 0, 1) == 0);
    CHECK(turns_with(1, 0, 0, -1) == 2);
}

TEST_CASE("video: one that shows a part of its track is as long as that part") {
    Bytes file = media("colours.mp4");
    const size_t ticks = inside(file, "elst") + 8;
    put_number(file, ticks, number_at(file, ticks) / 2);
    std::string problem;
    const std::optional<File> half = video::read(file, problem);
    REQUIRE(half);
    CHECK(half->duration == doctest::Approx(0.5));
    // The others are there for a decoder, and never shown.
    CHECK(half->pictures.size() == 30);
    CHECK(half->in_time.size() == 15);
    CHECK(half->pictures[half->shown_at(0.5)].from == doctest::Approx(14.0 / 30));
}

TEST_CASE("video: at 60 and at 120 steps a second, each step has the picture whose time it is") {
    for (const char* name : kFiles) {
        const File file = read_whole(name);
        for (const int steps_a_second : {60, 120})
            for (int step = 0; step <= steps_a_second; ++step) {
                CAPTURE(step);
                const size_t nth = std::min<size_t>(size_t(step) * size_t(kPicturesASecond) / size_t(steps_a_second), 29);
                CHECK(file.shown_at(double(step) / steps_a_second) == file.in_time[nth]);
            }
        CHECK(file.shown_at(-1) == file.in_time.front());
    }
}

TEST_CASE("video: a decoder begins with a key picture, and with the one before for a picture that comes after its key but shows ahead of it") {
    const File file = read_whole("colours-hevc.mp4");
    size_t last_key = 0, key_before = 0, ahead = 0;
    for (size_t i = 0; i < file.pictures.size(); ++i) {
        CAPTURE(i);
        if (file.pictures[i].key) key_before = std::exchange(last_key, i);
        const bool shows_ahead = file.pictures[i].from < file.pictures[last_key].from;
        ahead += shows_ahead;
        CHECK(file.start_for(i) == (shows_ahead ? key_before : last_key));
    }
    CHECK(last_key > 0);
    CHECK(ahead > 0);
}

TEST_CASE("video: a file that is cut short is refused, wherever it is cut") {
    const Bytes index_last = media("colours.mp4"), index_first = media("phone.mov");
    const video::Picture last = read_whole("phone.mov").pictures.back();
    const std::pair<const Bytes&, size_t> files[] = {{index_last, index_last.size()}, {index_first, size_t(last.at + last.bytes)}};
    for (const auto& file : files)
        for (size_t n = 0; n < file.second; ++n) {
            CAPTURE(n);
            CHECK(!problem_of(Bytes(file.first.begin(), file.first.begin() + std::ptrdiff_t(n))).empty());
        }
    CHECK(problem_of(Bytes(index_first.begin(), index_first.end() - 200)) == "is cut short or damaged");
}

TEST_CASE("video: whatever byte of a file is damaged, what is read of it lies in the file") {
    for (const char* name : {"colours.mp4", "phone.mov"}) {
        const Bytes whole = media(name);
        for (size_t i = 0; i < whole.size(); ++i)
            for (const uint8_t wrong : {0x00, 0x7F, 0x80, 0xFF}) {
                Bytes damaged = whole;
                damaged[i] = std::byte(wrong);
                std::string problem;
                const std::optional<File> file = video::read(damaged, problem);
                CAPTURE(i);
                if (!file) {
                    CHECK(!problem.empty());
                    continue;
                }
                CHECK_FALSE(file->in_time.empty());
                CHECK(std::ranges::all_of(file->pictures, [&](const video::Picture& p) { return p.at + p.bytes <= damaged.size(); }));
            }
    }
}

TEST_CASE("video: a small file that says it holds more pictures than it has bytes is refused before memory is taken for them") {
    // One byte for each picture: four billion of them, and four million.
    CHECK(problem_of(with(media("colours.mp4"), "stsz", 4, {"\0\0\0\1\xFF\xFF\xFF\xFF", 8})) == "is damaged");
    CHECK(problem_of(with(media("colours.mp4"), "stsz", 4, {"\0\0\0\1\0\x3F\xFF\xFF", 8})) == "is damaged");
}

TEST_CASE("video: a file that can't be played says why") {
    const auto says = [](const Bytes& file, const char* part) {
        const std::string problem = problem_of(file);
        CAPTURE(problem);
        CHECK(problem.find(part) != std::string::npos);
    };
    says({}, "is no MP4 or MOV file");
    says(bytes_of("RIFF then AVI"), "is no MP4 or MOV file: ffmpeg");
    says(bytes_of("\x1A\x45\xDF\xA3 and so on"), "is WebM or Matroska");
    says(media("fragments.mp4"), "is in fragments");
    says(with(media("colours.mp4"), "stsd", 12, "av01"), "holds av01 video");
    says(with(media("colours.mp4"), "hdlr", 8, "soun"), "holds no pictures");
}

TEST_CASE("video: one is made with its upright size and its length, and reaches as far as it shows") {
    Board b;
    std::vector<std::string> said;
    b.w->on_error = [&](const std::string& what) { said.push_back(what); };
    const Id film = b.create(media("colours.mp4")), phone = b.create(media("phone.mov"));
    b.w->step();
    CHECK(b.video(film).width == 320);
    CHECK(b.video(film).height == 180);
    CHECK(b.video(phone).width == 180);
    CHECK(b.video(phone).height == 320);
    for (const Id id : {film, phone}) {
        CHECK(b.video(id).duration == doctest::Approx(1));
        REQUIRE(b.w->get<Bounds>(id));
        CHECK(b.w->get<Bounds>(id)->max.x == float(b.video(id).width));
        CHECK(b.w->get<Bounds>(id)->max.y == float(b.video(id).height));
        CHECK_FALSE(b.w->has<RenderFailure>(id));
    }
    CHECK(said.empty());
}

TEST_CASE("video: bytes that are no video make an entity that says so, with a size to show") {
    Board b;
    std::vector<std::string> said;
    b.w->on_error = [&](const std::string& what) { said.push_back(what); };
    const Id v = b.create(bytes_of("nope"));
    b.w->step();
    REQUIRE(b.w->get<RenderFailure>(v));
    CHECK(std::string_view(b.w->get<RenderFailure>(v)->why).starts_with("its file is no MP4 or MOV file"));
    REQUIRE(said.size() == 1);
    CHECK(said[0].find("its file is no MP4 or MOV file") != std::string::npos);
    CHECK(b.video(v).duration == 0);
    REQUIRE(b.w->get<Bounds>(v));
    CHECK(b.w->get<Bounds>(v)->max.x == 320);
    CHECK(b.w->get<Bounds>(v)->max.y == 180);
}

TEST_CASE("video: one that loops begins again on time, and nothing is written for it") {
    Board b;
    const Id v = b.create_a_second(true);
    video::play(*b.w, v, true);
    const Video playing = b.video(v);
    for (int step = 1; step <= 150; ++step) {
        CAPTURE(step);
        b.w->step();
        CHECK(video::position(*b.w, v) == doctest::Approx(double(step % 60) / 60));
        CHECK(same(b.video(v), playing));
    }
}

TEST_CASE("video: one that stops looping, or goes on at another rate, goes on from where it is") {
    Board b;
    const Id v = b.create_a_second(true);
    video::play(*b.w, v, true);
    for (int i = 0; i < 150; ++i) b.w->step();
    video::loop(*b.w, v, false);
    b.w->step();
    CHECK(b.video(v).playing);
    CHECK(video::position(*b.w, v) == doctest::Approx(31.0 / 60));
    for (int i = 0; i < 30; ++i) b.w->step();
    CHECK_FALSE(b.video(v).playing);
    CHECK(video::position(*b.w, v) == doctest::Approx(1));

    const Id fast = b.create_a_second(true);
    video::play(*b.w, fast, true);
    for (int i = 0; i < 150; ++i) b.w->step();
    video::rate(*b.w, fast, 2);
    CHECK(video::position(*b.w, fast) == doctest::Approx(0.5));
    for (int i = 0; i < 9; ++i) b.w->step();
    CHECK(video::position(*b.w, fast) == doctest::Approx(0.8));
}

TEST_CASE("video: one that ends is written alike on every iPad that shows it, whichever step brings the end there") {
    constexpr uint64_t kBegan = 1000;
    Board ipads[2];
    Id shown[2];
    for (int i = 0; i < 2; ++i) {
        World& w = *ipads[i].w;
        w.step();
        w.follow_registry(true);
        w.set_board_step(kBegan);
        shown[i] = ipads[i].create_a_second(false);
        video::play(w, shown[i], true);
        for (uint64_t step = kBegan; step < kBegan + 100; step += i ? 7 : 1) {
            w.set_board_step(step);
            w.step();
            CHECK(bool(ipads[i].video(shown[i]).playing) == (step < kBegan + 60));
        }
        CHECK(video::position(w, shown[i]) == doctest::Approx(1));
    }
    CHECK(same(ipads[0].video(shown[0]), ipads[1].video(shown[1])));
}

TEST_CASE("video: one that has ended plays from its start, and a seek stays inside it") {
    Board b;
    const Id v = b.create_a_second(false);
    video::seek(*b.w, v, 9);
    CHECK(video::position(*b.w, v) == doctest::Approx(1));
    video::play(*b.w, v, true);
    CHECK(video::position(*b.w, v) == 0);
    for (int i = 0; i < 30; ++i) b.w->step();
    CHECK(video::position(*b.w, v) == doctest::Approx(0.5));
    video::seek(*b.w, v, -5);
    CHECK(video::position(*b.w, v) == 0);

    const Id looped = b.create_a_second(true);
    video::seek(*b.w, looped, -0.25);
    CHECK(video::position(*b.w, looped) == doctest::Approx(0.75));
}
