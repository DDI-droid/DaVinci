#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/payload_view.hpp"
#include "davinci/render/renderer.hpp"
#include "agent/red_png.hpp"
#include "draws_from.hpp"
#include "null_device.hpp"
#include "test_world.hpp"

// The scene of an iPad holds what is near its view: what comes within NearView's first distance is made, and what is beyond the second goes.

using namespace dv;
using namespace dv::render;

namespace nearfiles {
struct Keeps { Hash128 file; };
}
DV_FIELDS(nearfiles::Keeps, file)

namespace {

// Strokes stand so far apart in a row, each between two hundreds: number 3 from 330 to 370, and a little more.
constexpr double kApart = 100, kWithin = 30;
constexpr int kWidth = 40;
constexpr Vec2 kScreen{400, 300};
constexpr int kMostFrames = 2000;

// Knows what its large buffers take together, which only outlines fill in these tests.
struct SizeDevice : NullDevice {
    static constexpr uint64_t kLarge = 512 << 10;
    std::map<Handle, uint64_t> large;
    uint64_t most = 0;

    Handle create_buffer(const BufferInfo& info) override {
        const Handle h = NullDevice::create_buffer(info);
        if (info.bytes >= kLarge) large[h] = info.bytes;
        uint64_t all = 0;
        for (const auto& [buffer, bytes] : large) all += bytes;
        most = std::max(most, all);
        return h;
    }
    void destroy(Handle h) override { large.erase(h); }
};

// Another outline for each number, all about as large.
std::vector<ink::Sample> scribble(int number) {
    std::vector<ink::Sample> out;
    for (int i = 0; i <= kWidth; ++i) out.push_back({float(i), 20 * std::sin(float(i * (std::abs(number) % 7 + 3)) / 10) + float(number) / 100, 0.5f, float(i) * 8});
    return out;
}

// Numbers that follow each other, as "3..7".
std::string runs(const std::set<int>& numbers) {
    std::string out;
    for (auto at = numbers.begin(); at != numbers.end();) {
        const int first = *at;
        int last = first;
        while (++at != numbers.end() && *at == last + 1) ++last;
        out += (out.empty() ? "" : ", ") + std::to_string(first) + ".." + std::to_string(last);
    }
    return out;
}

Placement at_x(double x) {
    Placement p;
    p.pos = {x, 0, 0};
    return p;
}

// An iPad's board, a row of strokes on it, and its display.
struct Pad {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Id board = lib.open();
    SizeDevice device;
    Renderer renderer;
    DeviceHandle target = device.create_texture({64, 64, kWorkingFormat, kUseAttachment});
    ViewParams view{{0, 0, 0}, 1, kScreen, 1};
    std::map<int, Id> row;
    int frames = 0;

    explicit Pad(bool knows_places = true) : renderer(*w, device, lib.order(), knows_places ? &lib.picking() : nullptr) {
        Description scene = draws_from(*w, Scope::Instances, {from_world("items", Kind::Buffer, {Source::Instances}), from_world("atlas", Kind::Buffer, {Source::Atlas}),
                                                              from_world("picture", Kind::Texture, {Source::Payload, Reflect<image::Image>::name, "encoded", kImageView})});
        scene.query = renderer.scene().kinds();
        REQUIRE(validate(scene) == "");
        renderer.set_scene(put(*w, scene));
    }
    GpuScene& scene() { return renderer.scene(); }
    Id stroke(int number) { return row[number] = ink::create(*w, scribble(number), {}, {}, at_x(number * kApart + kWithin)); }
    template <class F> void by_the_main_node(F&& change) {
        const Author own = w->author(), main_node{kNodeDevice, sync::kSyncAgent};
        w->collect(own);
        w->set_author(main_node);
        change();
        w->collect(main_node);
        w->set_author(own);
    }
    void fill(int first, int last) {
        by_the_main_node([&] {
            for (int i = first; i <= last; ++i) stroke(i);
        });
    }
    void frame() {
        w->step();
        RenderOptions options;
        options.shown_at = double(++frames) / 120;
        const RenderResult shown = renderer.render(view, target, 64, 64, options);
        CHECK(shown.failed.empty());
    }
    // Which entities the scene has items of.
    std::set<uint64_t> drawn() {
        std::set<uint64_t> out;
        for (const uint32_t item : scene().order()) {
            const ElementData& e = scene().elements()[scene().items()[item].element];
            out.insert(uint64_t(e.id[0]) | uint64_t(e.id[1]) << 32);
        }
        return out;
    }
    std::string held() {
        const std::set<uint64_t> all = drawn();
        std::set<int> numbers;
        for (const auto& [number, id] : row)
            if (all.contains(id.v)) numbers.insert(number);
        return runs(numbers);
    }
    template <class F> bool until(F&& done) {
        for (int i = 0; i < kMostFrames; ++i) {
            frame();
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        return false;
    }
    bool settle_inflight(const MakingTime& time) {
        for (int i = 0; i < kMostFrames; ++i) {
            w->step();
            if (w->payloads().loader->idle()) {
                const uint32_t before = scene().atlas().end();
                scene().update(1u << uint32_t(RenderMethod::IPadNative), time);
                if (w->payloads().loader->idle() && scene().atlas().end() == before) return true;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        return false;
    }
    // Which strokes the scene has once these are all, or after many frames.
    std::string comes_to(const std::string& expected) {
        until([&] { return held() == expected; });
        return held();
    }
    void look_at(double x, float zoom = 1) {
        view.camera.x = x;
        view.zoom = zoom;
    }
    void use_distances() {
        scene().atlas().at_most(6 << 20);
        fill(-400, 400);
        REQUIRE(until([&] { return scene().atlas().ordinary_full(); }));
        frame();
        by_the_main_node([&] {
            for (const auto& [number, id] : row) w->destroy(id);
        });
        row.clear();
        REQUIRE(until([&] { return drawn().empty() && !scene().atlas().pressure(); }));
    }
};

// A board of far more strokes than there is room for, all of them seen, and the scene once it is as full as it gets.
struct Full : Pad {
    static constexpr uint64_t kMost = 6 << 20;
    static constexpr int kSide = 750;
    // The view shows a third of the row and has another third on each side.
    static constexpr double kThird = 2 * kSide * kApart / 3;

    explicit Full(uint64_t limit = kMost, bool uniform = false, bool staged = false) {
        scene().atlas().at_most(limit);
        look_at(0, float(kScreen.x / kThird));
        if (staged) {
            bool medium = false;
            int next = 0;
            while (next < 128 && !medium) {
                fill(next, next + 3);
                next += 4;
                REQUIRE(until([&] {
                    const auto all = drawn();
                    for (const auto& [number, id] : row) if (!all.contains(id.v)) return false;
                    return w->payloads().loader->idle();
                }));
                for (const auto& [handle, bytes] : device.large) if (bytes < kMost * 3 / 4) medium = true;
            }
            REQUIRE(medium);
            fill(-kSide, -1);
            fill(next, kSide - 1);
        } else if (!uniform) fill(-kSide, kSide - 1);
        else by_the_main_node([&] {
            for (int i = -kSide; i < kSide; ++i) {
                auto points = scribble(0);
                for (auto& point : points) point.y += float(i) / 64;
                row[i] = ink::create(*w, points, {}, {}, at_x(i * kApart + kWithin));
            }
        });
        settle();
    }
    // Until nothing more comes or goes.
    void settle() {
        int same = 0;
        std::string before;
        until([&] {
            std::string now = held();
            same = now == before ? same + 1 : 0;
            before = std::move(now);
            return same == 100;
        });
    }
    // The strokes at the middle of the view that are all there, on each side of it.
    int whole_around(int middle) {
        const std::set<uint64_t> all = drawn();
        int out = 0;
        const auto there = [&](int number) { return !row.contains(number) || all.contains(row.at(number).v); };
        while (out < 2 * kSide && there(middle + out) && there(middle - out)) ++out;
        return out;
    }
};

} // namespace

TEST_CASE("near view files: panning does not request a near photo before the next look") {
    Pad pad;
    pad.use_distances();
    while (pad.frames % 30) pad.frame();
    const Hash128 file{7654321, 1234567};
    int asked = 0;
    pad.w->payloads().on_miss = [&](Hash128 h, bool ask) { if (ask && h == file) ++asked; };
    pad.by_the_main_node([&] {
        const Id photo = pad.w->create(pad.board);
        pad.w->set(photo, at_x(350));
        pad.w->set(photo, image::Image{file, 1, 1, 4, 0});
    });
    for (int i = 1; i < 30; ++i) {
        pad.look_at(i / 10.0);
        pad.frame();
    }
    CHECK(asked == 0);
    pad.look_at(3);
    pad.frame();
    CHECK(asked == 1);
}

TEST_CASE("near view files: visible photos go first and at most eight near files are requested") {
    Pad pad;
    pad.use_distances();
    const Hash128 visible = content_hash(kRedPng, sizeof(kRedPng));
    std::vector<Hash128> near;
    std::vector<Hash128> asked;
    pad.w->payloads().on_miss = [&](Hash128 h, bool ask) {
        if (ask && std::find(asked.begin(), asked.end(), h) == asked.end()) asked.push_back(h);
    };
    pad.by_the_main_node([&] {
        const Id shown = pad.w->create(pad.board);
        pad.w->set(shown, at_x(0));
        pad.w->set(shown, image::Image{visible, 1, 1, 4, 0});
        for (int i = 0; i < 12; ++i) {
            const Id photo = pad.w->create(pad.board);
            const Hash128 file{uint64_t(1000 + i), 30};
            near.push_back(file);
            pad.w->set(photo, at_x(250 + 20 * i));
            pad.w->set(photo, image::Image{file, 1, 1, 4, 0});
        }
        const Id custom = pad.w->create(pad.board);
        const Hash128 file{2000, 30};
        near.push_back(file);
        pad.w->set(custom, at_x(520));
        pad.w->set(custom, image::Image{file, 1, 1, 4, 0});
        const Description look = draws_from(*pad.w, Scope::Element, {from_world("picture", Kind::Texture, {Source::Payload, Reflect<image::Image>::name, "encoded", kImageView})});
        pad.w->set(custom, RenderDescription{put(*pad.w, look)});
    });
    for (int i = 0; i < 180; ++i) pad.frame();
    CHECK(std::find(asked.begin(), asked.end(), visible) != asked.end());
    CHECK(std::none_of(near.begin(), near.end(), [&](Hash128 h) { return std::find(asked.begin(), asked.end(), h) != asked.end(); }));
    pad.w->payloads().put(kRedPng, sizeof(kRedPng), pad.w->step_number());
    for (int i = 0; i < 180; ++i) pad.frame();
    size_t near_asked = 0;
    for (Hash128 h : near) near_asked += std::find(asked.begin(), asked.end(), h) != asked.end();
    CHECK(near_asked == 8);
}

TEST_CASE("near view files: a small board keeps a far photo file") {
    Pad pad;
    Id picture;
    pad.by_the_main_node([&] { picture = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(3000), pad.board); });
    const Hash128 file = pad.w->get<image::Image>(picture)->encoded;
    pad.w->payloads().may_discard_image = [=](Hash128 h) { return h == file; };
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK(pad.w->payloads().has(file));
}

TEST_CASE("near view files: a far photo gives up its file and asks for it again when near") {
    Pad pad;
    pad.use_distances();
    Id picture;
    pad.by_the_main_node([&] { picture = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(3000), pad.board); });
    const Hash128 file = pad.w->get<image::Image>(picture)->encoded;
    REQUIRE(file);
    pad.w->payloads().may_discard_image = [=](Hash128 h) { return h == file; };
    int asked = 0;
    pad.w->payloads().ask_peers = [&](Hash128 h) { if (h == file) ++asked; };
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK_FALSE(pad.w->payloads().has(file));
    CHECK(asked == 0);
    pad.look_at(3000);
    REQUIRE(pad.until([&] { return asked > 0; }));
    for (int i = 0; i < 30; ++i) {
        pad.frame();
        CHECK_FALSE(pad.w->payloads().has(file));
    }
    pad.w->payloads().put(kRedPng, sizeof(kRedPng), pad.w->step_number());
    CHECK(pad.until([&] { return pad.w->payloads().has(file) && pad.drawn().contains(picture.v); }));
}

TEST_CASE("near view files: a shared file stays while either photo is near") {
    Pad pad;
    pad.use_distances();
    Id near, far;
    pad.by_the_main_node([&] {
        near = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(0), pad.board);
        far = pad.w->create(pad.board);
        pad.w->set(far, at_x(3000));
        pad.w->set(far, *pad.w->get<image::Image>(near));
    });
    const Hash128 file = pad.w->get<image::Image>(near)->encoded;
    pad.w->payloads().may_discard_image = [=](Hash128 h) { return h == file; };
    REQUIRE(pad.until([&] { return pad.drawn().contains(near.v); }));
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK(pad.w->payloads().has(file));
    CHECK_FALSE(pad.drawn().contains(far.v));
}

TEST_CASE("near view files: a whole-board scene keeps files used by another scene") {
    Pad pad;
    pad.use_distances();
    Id picture;
    pad.by_the_main_node([&] { picture = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(3000), pad.board); });
    const Hash128 file = pad.w->get<image::Image>(picture)->encoded;
    pad.w->payloads().may_discard_image = [=](Hash128 h) { return h == file; };
    {
        GpuScene whole(*pad.w, pad.lib.order(), &pad.lib.picking());
        for (int i = 0; i < 1202; ++i) {
            pad.frame();
            pad.w->payloads().sweep(pad.w->step_number(), 600);
        }
        CHECK(pad.w->payloads().has(file));
    }
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK_FALSE(pad.w->payloads().has(file));
}

TEST_CASE("near view files: a pinned photo stays and can be released after it is unpinned") {
    Pad pad;
    pad.use_distances();
    Id picture;
    pad.by_the_main_node([&] { picture = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(3000), pad.board); });
    const Hash128 file = pad.w->get<image::Image>(picture)->encoded;
    pad.w->payloads().may_discard_image = [=](Hash128 h) { return h == file; };
    pad.w->payloads().pin(file, true);
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK(pad.w->payloads().has(file));
    pad.w->payloads().pin(file, false);
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK_FALSE(pad.w->payloads().has(file));
}

TEST_CASE("near view files: a non-image component keeps the same file") {
    Pad pad;
    pad.use_distances();
    Id picture;
    pad.by_the_main_node([&] { picture = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(3000), pad.board); });
    const Hash128 file = pad.w->get<image::Image>(picture)->encoded;
    const Id keeps = pad.w->create();
    pad.w->set(keeps, nearfiles::Keeps{file});
    pad.w->payloads().may_discard_image = [=](Hash128 h) { return h == file; };
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK(pad.w->payloads().has(file));
    pad.w->destroy(keeps);
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK_FALSE(pad.w->payloads().has(file));
}

TEST_CASE("near view files: a photo made here stays until the main node confirms it") {
    Pad pad;
    pad.use_distances();
    const Id picture = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(3000), pad.board);
    const Hash128 file = pad.w->get<image::Image>(picture)->encoded;
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK(pad.w->payloads().has(file));
}

TEST_CASE("near view files: a photo in view keeps its file through a sweep") {
    Pad pad;
    pad.use_distances();
    Id picture;
    pad.by_the_main_node([&] { picture = image::create(*pad.w, kRedPng, sizeof(kRedPng), at_x(0), pad.board); });
    const Hash128 file = pad.w->get<image::Image>(picture)->encoded;
    pad.w->payloads().may_discard_image = [=](Hash128 h) { return h == file; };
    REQUIRE(pad.until([&] { return pad.drawn().contains(picture.v); }));
    for (int i = 0; i < 1202; ++i) {
        pad.frame();
        pad.w->payloads().sweep(pad.w->step_number(), 600);
    }
    CHECK(pad.w->payloads().has(file));
    CHECK(pad.drawn().contains(picture.v));
}

TEST_CASE("near view: a small board stays whole while panning, then uses distances after it grows") {
    Pad pad;
    pad.scene().atlas().at_most(6 << 20);
    pad.fill(-30, 30);
    int makes = 0;
    pad.scene().image_here = [&](Id, bool) { ++makes; return OnDevice::All; };
    const Id picture = pad.w->create(Id{});
    pad.w->set(picture, at_x(3000));
    pad.w->set(picture, image::Image{Hash128{3, 4}, 40, 30, 4, 0});
    REQUIRE(pad.until([&] { return pad.drawn().size() == 62; }));
    const auto original = pad.drawn();
    const int before = makes;
    for (int i = 0; i < 400; ++i) {
        pad.look_at(i % 2 ? 3000 : -3000);
        pad.frame();
        CHECK(pad.drawn() == original);
    }
    CHECK(makes == before);
    pad.look_at(0);
    pad.fill(-400, -31);
    pad.fill(31, 400);
    REQUIRE(pad.until([&] { return pad.scene().atlas().half_full(); }));
    REQUIRE(pad.until([&] { return pad.drawn().contains(pad.row[0].v) && !pad.drawn().contains(pad.row[30].v); }));
    pad.look_at(40000);
    CHECK(pad.until([&] { return pad.drawn().contains(pad.row[400].v) && !pad.drawn().contains(pad.row[-30].v); }));
}

TEST_CASE("near view: a board stays whole past half the limit while there is room") {
    Pad pad;
    pad.scene().atlas().at_most(6 << 20);
    pad.look_at(0, 0.02f);
    int n = 0;
    while (n < 1000 && !pad.scene().atlas().half_full()) {
        pad.stroke(n++);
        pad.frame();
    }
    REQUIRE(pad.scene().atlas().half_full());
    REQUIRE_FALSE(pad.scene().atlas().full());
    REQUIRE(pad.until([&] { return pad.drawn().size() == size_t(n); }));
    pad.look_at(0);
    for (int i = 0; i < 200; ++i) pad.frame();
    for (int i = 0; i < n; ++i) CHECK(pad.drawn().contains(pad.row[i].v));
}

TEST_CASE("near view: a scene admits what is near and keeps what moved far while there is room") {
    Pad pad;
    pad.use_distances();
    pad.fill(-30, 30);
    CHECK(pad.comes_to("-6..5") == "-6..5");
    pad.look_at(400);
    CHECK(pad.comes_to("-6..9") == "-6..9");
    pad.look_at(800);
    CHECK(pad.comes_to("-6..13") == "-6..13");
    pad.look_at(400);
    CHECK(pad.comes_to("-6..13") == "-6..13");
    pad.look_at(2000);
    CHECK(pad.comes_to("-6..25") == "-6..25");
    pad.look_at(-2000);
    CHECK(pad.comes_to("-26..-15, -6..25") == "-26..-15, -6..25");
}

TEST_CASE("near view: code sets both distances on the machine's entity, and with large ones the scene holds the whole board") {
    Pad pad;
    pad.use_distances();
    pad.fill(-30, 30);
    CHECK(pad.comes_to("-6..5") == "-6..5");
    const Id machine = machines::machine_of(*pad.w, machines::own_board(*pad.w));
    pad.w->set(machine, NearView{2, 3});
    CHECK(pad.comes_to("-10..9") == "-10..9");
    pad.w->set(machine, NearView{0, 0.5f});
    CHECK(pad.comes_to("-10..9") == "-10..9");
    pad.w->set(machine, NearView{1000, 1000});
    CHECK(pad.comes_to("-30..30") == "-30..30");
}

TEST_CASE("near view: a pinch queues tiles rather than the whole board, and the view fills") {
    Pad pad;
    pad.use_distances();
    pad.scene().atlas().at_most(uint64_t(3) << 29);
    pad.fill(-1500, 1500);
    REQUIRE(pad.until([&] { return pad.drawn().contains(pad.row[0].v); }));
    pad.look_at(0, 0.005f);
    MakingTime time;
    time.shown = Box2{{-40000, -30000}, {40000, 30000}};
    time.until = std::chrono::steady_clock::time_point{};
    pad.scene().update(1u << uint32_t(RenderMethod::IPadNative), time);
    CHECK(pad.scene().pending_near() <= 640);
    CHECK(pad.until([&] {
        const auto drawn = pad.drawn();
        for (int i = -399; i <= 399; ++i) if (!drawn.contains(pad.row[i].v)) return false;
        return true;
    }));
}

TEST_CASE("near view: zooming out brings what is near then, and zooming in keeps it while there is room") {
    Pad pad;
    pad.use_distances();
    pad.fill(-30, 30);
    CHECK(pad.comes_to("-6..5") == "-6..5");
    pad.look_at(0, 0.5f);
    CHECK(pad.comes_to("-12..11") == "-12..11");
    pad.look_at(0, 0.1f);
    CHECK(pad.comes_to("-30..30") == "-30..30");
    pad.look_at(0);
    CHECK(pad.comes_to("-30..30") == "-30..30");
}

TEST_CASE("near view: moving near admits a stroke, and moving far keeps it while there is room") {
    Pad pad;
    pad.use_distances();
    pad.fill(-1, 1);
    const Id group = pad.w->create(pad.board, at_x(5000));
    const Id inside = ink::create(*pad.w, scribble(7), {}, {}, at_x(20), group);
    CHECK(pad.comes_to("-1..1") == "-1..1");
    CHECK_FALSE(pad.drawn().contains(inside.v));
    pad.w->set(group, at_x(100));
    pad.w->set(pad.row[0], at_x(-5000));
    CHECK(pad.until([&] { const auto* at = pad.w->get<WorldPlacement>(pad.row[0]); return at && at->pos.x < -4000 && pad.drawn().contains(inside.v) && pad.held() == "-1..1"; }));
    pad.w->set(group, at_x(-5000));
    pad.w->set(pad.row[0], at_x(0));
    CHECK(pad.until([&] { const auto* at = pad.w->get<WorldPlacement>(inside); return at && at->pos.x < -4000 && pad.drawn().contains(inside.v) && pad.held() == "-1..1"; }));
}

TEST_CASE("near view: a far picture isn't asked for and has no draw of its own, a far text has no glyphs, and both come with the view") {
    Pad pad;
    pad.use_distances();
    std::ifstream font(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>(font), std::istreambuf_iterator<char>()};
    const Id text = text::create(*pad.w, "far", text::add_font(*pad.w, bytes.data(), bytes.size()), {}, at_x(3000));
    const Id picture = pad.w->create(Id{});
    pad.w->set(picture, at_x(2900));
    // Its file is nowhere, so one that is asked for waits.
    pad.w->set(picture, image::Image{Hash128{3, 4}, 40, 30, 4, 0});
    pad.stroke(0);
    CHECK(pad.comes_to("0..0") == "0..0");
    for (int i = 0; i < 20; ++i) pad.frame();
    CHECK_FALSE(pad.scene().waits(picture));
    CHECK_FALSE(pad.drawn().contains(text.v));
    CHECK(pad.scene().size() == 1);
    pad.look_at(2500);
    CHECK(pad.until([&] { return pad.scene().waits(picture) && pad.drawn().contains(text.v); }));
}

TEST_CASE("near view: what is dragged or drawn here is there in every frame, wherever the view goes") {
    Pad pad;
    pad.use_distances();
    pad.fill(-30, 30);
    CHECK(pad.comes_to("-6..5") == "-6..5");
    const Id dragged = pad.row[1];
    double x = 0;
    std::set<int> missed;
    for (int i = 0; i < 200; ++i) {
        // Six points a frame, as fast as a hand at the edge of the screen.
        x += 6;
        pad.look_at(x);
        pad.w->set(dragged, at_x(x + 100));
        const Id drawn = ink::create(*pad.w, scribble(200 + i), {}, {}, at_x(x - 100));
        pad.frame();
        const std::set<uint64_t> all = pad.drawn();
        if (!all.contains(dragged.v) || !all.contains(drawn.v)) missed.insert(i);
    }
    CHECK_MESSAGE(missed.empty(), "missing in the frames " << runs(missed));
}

TEST_CASE("near view: a long pan takes no more room among the outlines than its first part") {
    constexpr int kStrokes = 400, kFirst = 500;
    constexpr double kEachFrame = 25;
    Pad pad;
    pad.use_distances();
    pad.scene().atlas().at_most(3 << 20);
    pad.fill(0, kStrokes);
    const int start = pad.frames;
    uint32_t early = 0, late = 0;
    for (double x = 0; x < kStrokes * kApart; x += kEachFrame) {
        pad.look_at(x);
        pad.frame();
        uint32_t& most = pad.frames - start <= kFirst ? early : late;
        most = std::max(most, pad.scene().atlas().end());
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    pad.scene().atlas().at_most(uint64_t(3) << 29);
    pad.look_at(kStrokes * kApart / 2, 0.005f);
    CHECK(pad.until([&] { return pad.held() == "0.." + std::to_string(kStrokes); }));
    const uint32_t whole = pad.scene().atlas().end();
    MESSAGE("texels: " << early << " in the first " << kFirst << " frames, " << late << " after them, " << whole << " for the whole row");
    CHECK(late < whole / 2);
    CHECK(late < early * 5 / 4);
}

TEST_CASE("near view: the outlines stay within their GPU memory, also while a larger buffer takes over, and fill it from the middle of the view") {
    Full full(Full::kMost, false, true);
    MESSAGE("at most " << full.device.most << " bytes of " << Full::kMost << ", held: " << full.held());
    CHECK(full.device.most <= Full::kMost);
    // The most of it is used, but for what the smaller buffer took before.
    CHECK(full.device.most > Full::kMost / 4 * 3);
    CHECK(uint64_t(full.scene().atlas().end()) * sizeof(Texel) > Full::kMost / 2);
    const int around = full.whole_around(0);
    CHECK(around > 50);
    CHECK(full.scene().size() < size_t(around) * 3);
}

TEST_CASE("near view: without room for all, what is in the middle of the view takes the place of what is far from it") {
    Full full(384 << 10, true);
    const int before = full.whole_around(0);
    const int there = 400;
    CHECK_FALSE(full.drawn().contains(full.row[there].v));
    full.look_at(there * kApart, full.view.zoom);
    CHECK(full.until([&] { return full.whole_around(there) >= before * 2 / 3; }));
    CHECK(full.device.most <= Full::kMost);
    // Close up there is room for all that is near, and nothing else is left.
    full.look_at(-600 * kApart);
    CHECK(full.until([&] { return full.whole_around(-600) >= 6 && full.drawn().size() <= 20; }));
    CHECK(full.device.most <= Full::kMost);
}

TEST_CASE("near view: in view takes room from offscreen outlines in the same square") {
    Pad pad;
    pad.scene().atlas().at_most(1 << 20);
    const Id machine = machines::machine_of(*pad.w, machines::own_board(*pad.w));
    pad.w->set(machine, NearView{1000, 1000});
    pad.look_at(256, 0.5f);
    pad.by_the_main_node([&] {
        for (int i = 0; i < 500; ++i) ink::create(*pad.w, scribble(i), {}, {}, at_x(250 + i % 200));
    });
    REQUIRE(pad.until([&] { return pad.scene().atlas().full(); }));
    pad.look_at(25, 20);
    pad.frame();
    for (int n : {10000, 10001}) {
        std::vector<ink::Sample> points = scribble(n);
        for (auto& point : points) point.y -= float(n) / 100;
        if (n == 10001) for (int i = 1; i <= 80; ++i) points.push_back({float(40 + i), float(i % 7), 0.5f, float((40 + i) * 8)});
        Id visible;
        pad.by_the_main_node([&] { visible = ink::create(*pad.w, points, {}, {}, at_x(25)); });
        CHECK(pad.until([&] { return pad.drawn().contains(visible.v); }));
    }
}

TEST_CASE("near view: a waiting long stroke is found by its bounds, not its place") {
    Pad pad;
    pad.scene().atlas().at_most(1 << 20);
    const Id machine = machines::machine_of(*pad.w, machines::own_board(*pad.w));
    pad.w->set(machine, NearView{1000, 1000});
    pad.look_at(256, 0.5f);
    pad.by_the_main_node([&] {
        for (int i = 0; i < 500; ++i) ink::create(*pad.w, scribble(i), {}, {}, at_x(250 + i % 200));
    });
    REQUIRE(pad.until([&] { return pad.scene().atlas().full(); }));
    pad.look_at(25, 20);
    pad.frame();
    std::vector<ink::Sample> points;
    for (int i = 0; i <= 80; ++i) points.push_back({float(i * 4), 10 * std::sin(float(i)), 0.5f, float(i * 8)});
    Id visible;
    pad.by_the_main_node([&] { visible = ink::create(*pad.w, points, {}, {}, at_x(-200)); });
    CHECK(pad.until([&] { return pad.drawn().contains(visible.v); }));
}

TEST_CASE("near view: visible strokes are not made and dropped in turns at rest") {
    Pad pad;
    std::map<uint64_t, int> made;
    pad.scene().add_maker(Reflect<ink::Stroke>::name, [&](World& w, Id id, ItemBuilder& out) {
        ++made[id.v];
        const ink::Stroke* stroke = w.get<ink::Stroke>(id);
        if (!stroke) return;
        std::vector<Vec2> points = ink::outline(w, id);
        if (points.size() < 3) { if (stroke->noutline) out.wait(); return; }
        const Lookup l = out.encoded(std::move(points));
        if (l.found != Found::Ready) return;
        const Blob& b = *l.blob;
        out.outline({b.origin.x + b.box.x / b.scale, b.origin.y + b.box.y / b.scale, b.origin.x + b.box.z / b.scale, b.origin.y + b.box.w / b.scale}, b.box, l, {1, 1, 1, 1});
    }, {Reflect<ink::Unsettled>::name});
    pad.scene().atlas().at_most(1 << 20);
    const Id machine = machines::machine_of(*pad.w, machines::own_board(*pad.w));
    pad.w->set(machine, NearView{1000, 1000});
    pad.look_at(256, 0.5f);
    pad.by_the_main_node([&] {
        for (int i = 0; i < 500; ++i) ink::create(*pad.w, scribble(i), {}, {}, at_x(250 + i % 200));
    });
    REQUIRE(pad.until([&] { return pad.scene().atlas().full(); }));
    pad.look_at(25, 20);
    pad.frame();
    std::vector<Id> visible;
    pad.by_the_main_node([&] {
        for (int i = 0; i < 2; ++i) {
            auto points = scribble(20000 + i);
            for (auto& point : points) point.y -= float(20000 + i) / 100;
            visible.push_back(ink::create(*pad.w, points, {}, {}, at_x(25 + i)));
        }
    });
    REQUIRE(pad.until([&] { const auto shown = pad.drawn(); return shown.contains(visible[0].v) && shown.contains(visible[1].v) && pad.w->payloads().loader->idle(); }));
    const int first = made[visible[0].v], second = made[visible[1].v];
    for (int i = 0; i < 200; ++i) {
        pad.frame();
        const auto shown = pad.drawn();
        CHECK(shown.contains(visible[0].v));
        CHECK(shown.contains(visible[1].v));
    }
    CHECK(made[visible[0].v] == first);
    CHECK(made[visible[1].v] == second);
}

TEST_CASE("near view: the reserve is replenished while local strokes are drawn and dragged") {
    Pad pad;
    pad.scene().atlas().at_most(1 << 20);
    const Id machine = machines::machine_of(*pad.w, machines::own_board(*pad.w));
    pad.w->set(machine, NearView{1000, 1000});
    pad.look_at(256, 0.5f);
    pad.by_the_main_node([&] {
        for (int i = 0; i < 500; ++i) ink::create(*pad.w, scribble(i), {}, {}, at_x(250 + i % 200));
    });
    REQUIRE(pad.until([&] { return pad.scene().atlas().full(); }));
    pad.look_at(25, 20);
    pad.frame();
    Id dragged;
    int missing = 0;
    for (int i = 0; i < 24; ++i) {
        auto points = scribble(30000 + i);
        for (auto& point : points) point.y -= float(30000 + i) / 100;
        const Id drawn = ink::create(*pad.w, points, {}, {}, at_x(20 + i % 10));
        if (!dragged) dragged = drawn;
        pad.w->set(dragged, at_x(20 + i % 10));
        pad.frame();
        missing += !pad.drawn().contains(drawn.v) || !pad.drawn().contains(dragged.v);
    }
    CHECK_MESSAGE(missing == 0, "missing local work in " << missing << " frames");
}

TEST_CASE("near view: without room, what another machine draws in the middle of the view takes the place of what is far from it") {
    Full full;
    full.look_at(0, 0.04f);
    full.frame();
    Id drawn;
    full.by_the_main_node([&] { drawn = ink::create(*full.w, scribble(5000), {}, {}, at_x(0)); });
    CHECK(full.until([&] { return full.drawn().contains(drawn.v); }));
    CHECK(full.device.most <= Full::kMost);
}

TEST_CASE("near view: visible outlines keep their place when the view is full") {
    Full full;
    REQUIRE(full.scene().atlas().full());
    const auto before = full.drawn();
    Id drawn;
    full.by_the_main_node([&] { drawn = ink::create(*full.w, scribble(5000), {}, {}, at_x(0)); });
    for (int i = 0; i < 200; ++i) {
        full.frame();
        const auto after = full.drawn();
        CHECK_FALSE(after.contains(drawn.v));
        for (uint64_t id : before) if (full.w->has<ink::Stroke>(Id(id))) CHECK(after.contains(id));
    }
}

TEST_CASE("near view: a refused outline does not evict a far stroke while room is not short") {
    Pad pad;
    pad.use_distances();
    for (int i = 0; i < 130; ++i) pad.frame();
    pad.scene().atlas().at_most(1 << 20);
    pad.look_at(5000);
    Id far;
    pad.by_the_main_node([&] { far = ink::create(*pad.w, scribble(7), {}, {}, at_x(5000)); });
    REQUIRE(pad.until([&] { return pad.drawn().contains(far.v); }));
    pad.look_at(0);
    pad.frame();
    const std::vector<Vec2> points = ink::outline(*pad.w, far);
    const uint64_t used = uint64_t(pad.scene().atlas().end()) * sizeof(Texel);
    REQUIRE(used > 0);
    pad.scene().atlas().at_most(used * 2);
    REQUIRE(pad.scene().atlas().outline(Hash128{123, 456}, points, false).found == Found::Waiting);
    REQUIRE_FALSE(pad.scene().atlas().pressure());
    Id waiting;
    pad.by_the_main_node([&] { waiting = ink::create(*pad.w, scribble(8), {}, {}, at_x(0)); });
    REQUIRE(pad.until([&] { return pad.w->has<WorldPlacement>(waiting); }));
    for (int i = 0; i < 100; ++i) {
        pad.frame();
        CHECK(pad.drawn().contains(far.v));
    }
}

TEST_CASE("near view: local drawing keeps appearing even when all holders are in view") {
    Full full;
    REQUIRE(full.scene().atlas().full());
    int missing = 0;
    for (int i = 0; i < 80; ++i) {
        const Id drawn = ink::create(*full.w, scribble(30000 + i), {}, {}, at_x(i));
        full.frame();
        missing += !full.drawn().contains(drawn.v);
    }
    CHECK_MESSAGE(missing == 0, "local strokes missing in " << missing << " frames");
}

TEST_CASE("near view: a stroke inside a held group stays while local work needs the reserve") {
    Full full;
    const Id group = full.w->create(full.board, at_x(20000));
    full.w->set(group, input::Held{});
    const Id dragged = ink::create(*full.w, scribble(7), {}, {}, at_x(0), group);
    full.frame();
    REQUIRE(full.drawn().contains(dragged.v));
    int missing = 0;
    for (int i = 0; i < 80; ++i) {
        full.w->set(group, at_x(20000 + i % 2));
        ink::create(*full.w, scribble(31000 + i), {}, {}, at_x(i));
        full.frame();
        missing += !full.drawn().contains(dragged.v);
    }
    CHECK_MESSAGE(missing == 0, "held group's stroke missing in " << missing << " frames");
}

TEST_CASE("near view: a waiting stroke moved into a still view is shown") {
    for (bool group : {false, true}) {
        Pad pad;
        pad.scene().atlas().at_most(1 << 20);
        const Id machine = machines::machine_of(*pad.w, machines::own_board(*pad.w));
        pad.w->set(machine, NearView{1000, 1000});
        pad.look_at(256, 0.5f);
        pad.by_the_main_node([&] {
            for (int i = 0; i < 500; ++i) ink::create(*pad.w, scribble(i), {}, {}, at_x(250 + i % 200));
        });
        REQUIRE(pad.until([&] { return pad.scene().atlas().full(); }));
        pad.look_at(25, 20);
        pad.frame();
        Id parent, stroke;
        pad.by_the_main_node([&] {
            if (group) parent = pad.w->create(pad.board, at_x(250));
            stroke = ink::create(*pad.w, scribble(7), {}, {}, at_x(group ? 0 : 250), parent);
        });
        REQUIRE(pad.until([&] { const auto* at = pad.w->get<WorldPlacement>(stroke); return at && at->pos.x > 200; }));
        CHECK_FALSE(pad.drawn().contains(stroke.v));
        pad.by_the_main_node([&] { pad.w->set(group ? parent : stroke, at_x(25)); });
        CHECK(pad.until([&] { return pad.drawn().contains(stroke.v); }));
    }
}

TEST_CASE("near view: moving a waiter into a still view rearms a finished room scan") {
    for (bool group : {false, true}) {
        Pad pad;
        pad.scene().atlas().at_most(1 << 20);
        const Id machine = machines::machine_of(*pad.w, machines::own_board(*pad.w));
        pad.w->set(machine, NearView{1000, 1000});
        pad.look_at(256, 0.5f);
        pad.by_the_main_node([&] {
            for (int i = 0; i < 500; ++i) ink::create(*pad.w, scribble(i), {}, {}, at_x(250 + i % 200));
        });
        REQUIRE(pad.until([&] { return pad.scene().atlas().full(); }));
        pad.look_at(25, 20);
        pad.frame();
        Id parent, stroke;
        pad.by_the_main_node([&] {
            if (group) parent = pad.w->create(pad.board, at_x(250));
            stroke = ink::create(*pad.w, scribble(7), {}, {}, at_x(group ? 0 : 250), parent);
        });
        REQUIRE(pad.until([&] { const auto* at = pad.w->get<WorldPlacement>(stroke); return at && at->pos.x > 200 && pad.scene().pending_eviction_scan() == 0 && pad.w->payloads().loader->idle(); }));
        REQUIRE_FALSE(pad.drawn().contains(stroke.v));
        pad.by_the_main_node([&] { pad.w->set(group ? parent : stroke, at_x(25)); });
        CHECK(pad.until([&] { return pad.drawn().contains(stroke.v); }));
    }
}

TEST_CASE("near view: a full settled view does not scan waiting queues at rest") {
    Full full;
    REQUIRE(full.scene().atlas().full());
    const uint64_t reserve_before = full.scene().atlas().reserve_events();
    for (int i = 0; i < 100 && full.scene().atlas().reserve_events() == reserve_before; ++i) {
        ink::create(*full.w, scribble(30000 + i), {}, {}, at_x(i));
        full.frame();
    }
    REQUIRE(full.scene().atlas().reserve_events() > reserve_before);
    MakingTime time;
    time.shown = Box2{{-Full::kThird / 2, -Full::kThird * 3 / 8}, {Full::kThird / 2, Full::kThird * 3 / 8}};
    time.until = std::chrono::steady_clock::time_point{};
    REQUIRE(full.settle_inflight(time));
    const uint64_t before = full.scene().queue_scans();
    for (int i = 0; i < 100; ++i) full.frame();
    CHECK(full.scene().queue_scans() == before);
}

TEST_CASE("near view: a whole loaded board has no waiting-queue scans at rest") {
    Pad pad;
    pad.fill(-30, 30);
    const auto loaded = [&](size_t count) {
        uint32_t end = pad.scene().atlas().end();
        uint64_t scans = pad.scene().queue_scans();
        return pad.until([&] {
            const uint32_t now_end = pad.scene().atlas().end();
            const uint64_t now_scans = pad.scene().queue_scans();
            const bool ready = pad.drawn().size() == count && !pad.scene().pending_work() && pad.w->payloads().loader->idle() && now_end == end && now_scans == scans;
            end = now_end;
            scans = now_scans;
            return ready;
        });
    };
    REQUIRE(loaded(61));
    uint64_t before = pad.scene().queue_scans();
    for (int i = 0; i < 100; ++i) pad.frame();
    CHECK(pad.scene().queue_scans() == before);
    pad.stroke(31);
    REQUIRE(loaded(62));
    before = pad.scene().queue_scans();
    for (int i = 0; i < 100; ++i) pad.frame();
    CHECK(pad.scene().queue_scans() == before);
}

TEST_CASE("near view: what is drawn here is there at once, also when there is no room for more from elsewhere") {
    Full full;
    int missed = 0;
    for (int i = 0; i < 12; ++i) {
        const Id drawn = ink::create(*full.w, scribble(5000 + i), {}, {}, at_x(i * 10));
        full.frame();
        missed += !full.drawn().contains(drawn.v);
    }
    CHECK(missed == 0);
    CHECK(full.device.most <= Full::kMost);
}

TEST_CASE("near view: without room, a picture whose file isn't here keeps the area over its box, as that takes no room") {
    Full full;
    const Id picture = full.w->create(Id{});
    full.w->set(picture, at_x(Full::kThird / 3));
    full.w->set(picture, image::Image{Hash128{3, 4}, 40, 30, 4, 0});
    CHECK(full.until([&] { return full.drawn().contains(picture.v); }));
    full.by_the_main_node([&] {
        for (int i = 0; i < 12; ++i) ink::create(*full.w, scribble(5000 + i), {}, {}, at_x(i * 10));
    });
    int missed = 0;
    for (int i = 0; i < 300; ++i) {
        full.frame();
        missed += !full.drawn().contains(picture.v);
    }
    CHECK(missed == 0);
}

TEST_CASE("near view: a scene that isn't told what is where, as a node's, holds all of the board") {
    Pad node(false);
    node.fill(-30, 30);
    CHECK(node.comes_to("-30..30") == "-30..30");
    node.look_at(2000);
    for (int i = 0; i < 100; ++i) node.frame();
    CHECK(node.held() == "-30..30");
}
