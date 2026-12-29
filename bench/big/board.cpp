#include "board.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <stdexcept>

#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/tree_sync.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"

namespace big {

namespace {

using dv::Id;
using dv::World;

constexpr size_t kBatch = 1000, kNear = 4000;
// Each thing has a cell of this many points; a page is 20 by 20 of them, or less on a small board, and people fill page after page.
constexpr double kCell = 50, kPhotoCell = 700;
constexpr size_t kPage = 20;
constexpr double kPi2 = 6.283185307179586;
constexpr double kSampleMs = 1000.0 / 240;
// The mixed board: a few thousand entities of agents, and of the rest one image and fifteen texts in a hundred.
constexpr size_t kAgents = 3000, kImageEvery = 100, kTextEvery = 7;
constexpr uint32_t kImageWidth = 640, kImageHeight = 480, kPhotoWidth = 4032, kPhotoHeight = 3024;
constexpr float kImageScale = 0.25f, kPhotoScale = 0.15f;
constexpr int kJpegQuality = 85;
constexpr const char* kWords[] = {"budget", "the", "idea", "from", "Tuesday", "draw", "again", "why", "not", "smaller", "a", "wing", "test", "with", "less", "lift", "and", "more", "drag", "to", "check"};

dv::Vec2d cell(size_t i, size_t things) {
    const size_t across = std::min(kPage, size_t(std::ceil(std::sqrt(double(things)))));
    const size_t pages = size_t(std::ceil(std::sqrt(double(things) / double(across * across))));
    const size_t page = i / (across * across), at = i % (across * across);
    return {double(page % pages * across + at % across), double(page / pages * across + at / across)};
}

dv::Placement placed(dv::Vec2d at, float scale = 1) {
    dv::Placement p;
    p.pos = {at.x, at.y, 0};
    p.scale = {scale, scale, 1};
    return p;
}

// A picture with soft light and a sensor's noise, as large a JPEG file as a photo's.
std::vector<std::byte> photo(Random& random, uint32_t width, uint32_t height) {
    std::vector<double> across(width), down(height);
    const double fx = random.between(1, 9), fy = random.between(1, 9), phase = random.unit() * kPi2;
    for (uint32_t x = 0; x < width; ++x) across[x] = 60 + 50 * std::sin(fx * kPi2 * x / width + phase);
    for (uint32_t y = 0; y < height; ++y) down[y] = 60 + 50 * std::cos(fy * kPi2 * y / height);
    std::vector<uint8_t> rgb(size_t(width) * height * 3);
    size_t at = 0;
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const uint64_t noise = random.next();
            for (int c = 0; c < 3; ++c) rgb[at++] = uint8_t(across[x] + down[y] + double((noise >> (c * 8)) & 7) + 6 * c);
        }
    std::vector<std::byte> file;
    stbi_write_jpg_to_func([](void* to, void* data, int size) {
        const auto* bytes = static_cast<const std::byte*>(data);
        static_cast<std::vector<std::byte>*>(to)->insert(static_cast<std::vector<std::byte>*>(to)->end(), bytes, bytes + size);
    }, &file, int(width), int(height), 3, rgb.data(), kJpegQuality);
    return file;
}

std::string words(Random& random) {
    std::string out;
    for (size_t n = 3 + random.next() % 10; n > 0; --n) out += std::string(out.empty() ? "" : " ") + kWords[random.next() % std::size(kWords)];
    return out;
}

dv::Hash128 font(World& w) {
    std::ifstream file(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>(file), {}};
    if (bytes.empty()) throw std::runtime_error("cannot read the font");
    return dv::text::add_font(w, bytes.data(), bytes.size());
}

void write_as(World& w, dv::Author by) {
    w.collect(w.author());
    w.set_author(by);
}

} // namespace

uint64_t Random::next() {
    uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

std::vector<dv::ink::Sample> handwriting(Random& random) {
    const size_t n = 60 + random.next() % 141;
    const double width = random.between(18, 42), height = random.between(9, 24), loops = random.between(1.5, 5), phase = random.unit() * kPi2;
    std::vector<dv::ink::Sample> out(n);
    for (size_t i = 0; i < n; ++i) {
        const double u = double(i) / double(n - 1), turn = phase + loops * kPi2 * u;
        dv::ink::Sample& s = out[i];
        s.x = float(width * u + 0.35 * height * std::cos(turn) + random.between(-0.1, 0.1));
        s.y = float(height * (0.5 + 0.5 * std::sin(turn) * (0.7 + 0.3 * std::sin(2.3 * turn))) + random.between(-0.1, 0.1));
        s.pressure = float(0.5 + 0.25 * std::sin(0.7 * turn) + random.between(-0.02, 0.02));
        s.t = float(double(i) * kSampleMs);
        s.altitude = float(1 + 0.05 * std::sin(turn * 0.3));
        s.azimuth = float(0.8 + 0.05 * std::cos(turn * 0.2));
    }
    return out;
}

Id write_stroke(World& w, Id board, dv::Vec2d at, Random& random) {
    dv::ink::Brush brush;
    brush.size = 3;
    return dv::ink::create(w, handwriting(random), brush, dv::ink::Pen{1, true, false}, placed(at), board);
}

Plan fill(World& w, Id board, const std::string& kind, size_t things, const std::function<void()>& step) {
    const bool centred = kind == "centred", mixed = centred || kind == "mixed", photos = kind == "photos";
    if (!mixed && !photos && kind != "handwriting") throw std::runtime_error("no such board: " + kind);
    Random random;
    const dv::Author ipad{board.device(), dv::sync::kSyncAgent}, agent{dv::kNodeDevice, 1}, before = w.author();
    const double size = photos ? kPhotoCell : kCell;
    const dv::Hash128 face = mixed ? font(w) : dv::Hash128{};
    const size_t agents = mixed ? std::min(kAgents, things / 3) : 0;
    std::vector<std::pair<dv::Vec2d, Id>> all;
    Plan plan;
    plan.kind = kind;
    plan.things = things;
    for (size_t i = 0; i < things; ++i) {
        const dv::Vec2d c = cell(i, things);
        plan.side = std::max(plan.side, (std::max(c.x, c.y) + 1) * size);
    }
    plan.middle = {plan.side / 2, plan.side / 2};
    // How far from the middle, in screens.
    const auto off = [&](dv::Vec2d at) { return std::max(std::abs(at.x - plan.middle.x) / kScreen.x, std::abs(at.y - plan.middle.y) / kScreen.y); };
    for (size_t i = 0; i < things; ++i) {
        const dv::Vec2d c = cell(i, things), at{c.x * size, c.y * size};
        Id id;
        // Agents' entities stand among the others, so they are made all along.
        if (agents && i * agents / things != (i + 1) * agents / things) {
            write_as(w, agent);
            id = w.create(board, placed(at), AgentNote{{at.x, at.y, 0, 1}, uint32_t(i), 0});
        } else if (photos || (mixed && i % kImageEvery == 1 && (!centred || off(at) < 0.5))) {
            write_as(w, ipad);
            const std::vector<std::byte> file = photo(random, photos ? kPhotoWidth : kImageWidth, photos ? kPhotoHeight : kImageHeight);
            id = dv::image::create(w, file.data(), file.size(), placed(at, photos ? kPhotoScale : kImageScale), board);
        } else if (mixed && i % kTextEvery == 2) {
            write_as(w, agent);
            dv::text::Style style;
            style.max_width = 200;
            id = dv::text::create(w, words(random), face, style, placed(at), board);
            dv::text::layout(w, id);
        } else {
            write_as(w, ipad);
            id = write_stroke(w, board, at, random);
        }
        all.emplace_back(at, id);
        if ((i + 1) % kBatch == 0) step();
    }
    write_as(w, before);
    plan.mark = w.create(board, Mark{});
    step();
    plan.kids = things + 1;
    const size_t near = std::min(kNear, all.size());
    std::partial_sort(all.begin(), all.begin() + long(near), all.end(), [&](const auto& a, const auto& b) { return off(a.first) < off(b.first); });
    for (size_t i = 0; i < near; ++i) {
        plan.in_view += off(all[i].first) < 0.5;
        plan.near.push_back(all[i].second);
    }
    return plan;
}

void Plan::save(const std::string& dir) const {
    std::ofstream file(dir + "/plan.txt");
    file << kind << ' ' << things << ' ' << kids << ' ' << mark.v << ' ' << side << ' ' << in_view << ' ' << near.size() << '\n';
    for (Id id : near) file << id.v << '\n';
    if (!file.flush()) throw std::runtime_error("cannot write " + dir + "/plan.txt");
}

Plan Plan::load(const std::string& dir) {
    std::ifstream file(dir + "/plan.txt");
    Plan p;
    size_t n = 0;
    file >> p.kind >> p.things >> p.kids >> p.mark.v >> p.side >> p.in_view >> n;
    p.near.resize(n);
    for (Id& id : p.near) file >> id.v;
    if (!file) throw std::runtime_error("cannot read " + dir + "/plan.txt");
    p.middle = {p.side / 2, p.side / 2};
    return p;
}

} // namespace big
