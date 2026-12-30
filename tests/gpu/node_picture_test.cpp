#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>

#include "agent/red_png.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/render/renderer.hpp"
#include "gltf.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "test_world.hpp"

// What a node drew of an entity, drawn between everything else on the board: alike on every backend.
namespace gputest {
struct Ground {
    dv::Vec4 rgba;
};
} // namespace gputest

DV_FIELDS(gputest::Ground, rgba)

using namespace dv;
using namespace dv::render;

namespace {

constexpr uint32_t kSize = 64, kSide = 32;
constexpr float kTolerance = 2e-3f;
constexpr RenderOn kOnNode{RenderMethod::NodeEncode}, kOnIpad{RenderMethod::IPadNative};
const Vec4 kNothing{0, 0, 0, 0}, kBlue{0, 0, 1, 1}, kGreen{0, 1, 0, 1};

using Rgba8 = std::array<uint8_t, 4>;
constexpr Rgba8 kWhite{255, 255, 255, 255}, kBlack{0, 0, 0, 255};

// A stored value in linear light.
float linear(uint8_t v) {
    const float c = float(v) / 255;
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

Vec4 working(Rgba8 t) { return {linear(t[0]), linear(t[1]), linear(t[2]), float(t[3]) / 255}; }

Vec4 over(Vec4 top, Vec4 under) {
    const float rest = 1 - top.w;
    return {top.x + under.x * rest, top.y + under.y * rest, top.z + under.z * rest, top.w + under.w * rest};
}

struct OpenBoard {
    OpenBoard() { lib.open(); }
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
};

struct Board : OpenBoard {
    explicit Board(Device& device) : d(device), r(*w, device, lib.order()) {
        r.set_scene(put(*w, scene_description(gpu::library_shader(*w, "scene_cull"), gpu::library_shader(*w, "scene"), r.scene().kinds())));
        target = d.create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
        draw_whole();
    }
    ~Board() {
        for (DeviceHandle h : {target, texture}) d.destroy(h);
        const std::string problems = gpu::problems();
        INFO(problems);
        CHECK(problems.empty());
    }

    Id stroke(std::initializer_list<Vec2> ends, Vec4 srgb) {
        std::vector<ink::Sample> path;
        const Vec2 a = *ends.begin(), b = *(ends.end() - 1);
        for (int i = 0; i <= 40; ++i) {
            ink::Sample s;
            s.x = a.x + (b.x - a.x) * float(i) / 40;
            s.y = a.y + (b.y - a.y) * float(i) / 40;
            s.t = float(i) * 8;
            path.push_back(s);
        }
        ink::Brush brush;
        brush.size = 6;
        brush.thinning = brush.streamline = 0;
        brush.color = srgb;
        return ink::create(*w, path, brush, {}, Placement{}, lib.root());
    }
    // An entity in the middle of the board, drawn by a node.
    Id pictured() {
        const Id id = w->create(lib.root());
        Placement p;
        p.pos = {kSize / 2, kSize / 2, 0};
        w->set(id, p);
        w->set(id, kOnNode);
        return id;
    }
    void show(Id id, const std::function<Rgba8(uint32_t x, uint32_t y)>& paint, Quat turn = {}) {
        std::vector<std::byte> bytes;
        for (uint32_t y = 0; y < kSide; ++y)
            for (uint32_t x = 0; x < kSide; ++x)
                for (uint8_t v : paint(x, y)) bytes.push_back(std::byte(v));
        if (!texture) texture = d.create_texture({kSide, kSide, Format::RGBA8Srgb, kUseSampled});
        d.write_texture(texture, bytes);
        surface::Surface s;
        s.width = s.height = kSide;
        s.min = {-float(kSide) / 2, -float(kSide) / 2};
        s.max = {float(kSide) / 2, float(kSide) / 2};
        s.turn = turn;
        r.scene().show_picture(id, {texture, s});
    }
    // One step and the frame after it.
    void draw() {
        w->step();
        RenderOptions options;
        options.methods = 1u << uint32_t(RenderMethod::IPadNative);
        const ViewParams view{{kSize / 2.0, kSize / 2.0, 0}, 1, {float(kSize), float(kSize)}, 1};
        result = r.render(view, target, kSize, kSize, options);
        CHECK(result.failed == "");
        std::vector<std::byte> bytes;
        REQUIRE(d.read_texture(target, bytes));
        pixels.resize(bytes.size() / 2);
        for (size_t i = 0; i < pixels.size(); ++i) {
            uint16_t half = 0;
            std::memcpy(&half, bytes.data() + i * 2, 2);
            pixels[i] = from_half(half);
        }
    }
    // The frame once all that it draws with is there.
    void draw_whole() {
        draw();
        load_all(*w);
        draw();
    }
    void check(uint32_t x, uint32_t y, Vec4 want) const {
        const float* got = &pixels[(size_t(y) * kSize + x) * 4];
        const float wanted[] = {want.x, want.y, want.z, want.w};
        for (int i = 0; i < 4; ++i) {
            INFO("pixel " << x << "," << y << " channel " << i << " is " << got[i] << ", not " << wanted[i]);
            CHECK(std::abs(got[i] - wanted[i]) < kTolerance);
        }
    }

    Device& d;
    Renderer r;
    DeviceHandle target = kNoHandle, texture = kNoHandle;
    RenderResult result;
    std::vector<float> pixels;
};

Device* drawing_device() { return gpu::draws_scenes() ? gpu::device() : nullptr; }

// An entity drawn by a description of its own, which fills its bounds.
Description ground(Hash128 shader) {
    const auto from = [](std::string name, Kind kind, Source source, std::string type = {}) {
        Resource r;
        r.name = std::move(name);
        r.kind = kind;
        r.origin = Origin::World;
        r.world.source = source;
        r.world.type = std::move(type);
        return r;
    };
    Description d;
    d.resources = {from("target", Kind::Texture, Source::Target), from("view", Kind::Buffer, Source::View), from("element", Kind::Buffer, Source::Element),
                   from("color", Kind::Buffer, Source::Component, "gputest::Ground")};
    Pipeline p;
    p.shader = shader;
    p.vertex = "bounds_vertex";
    p.fragment = "solid_fragment";
    p.topology = Topology::TriangleStrip;
    d.pipelines = {p};
    Command draw;
    draw.pipeline = 0;
    draw.binds = {{"view", 1}, {"element", 2}, {"color", 3}};
    draw.count[0] = Count::of(4);
    Pass pass;
    pass.name = "fill";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {draw};
    d.passes = {pass};
    return d;
}

} // namespace

TEST_CASE("node picture: ink lies under it and over it, and shows through where it is see-through") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    b.stroke({{4, 40}, {60, 40}}, {1, 0, 0, 1});
    const Id id = b.pictured();
    b.stroke({{4, 24}, {60, 24}}, {0, 1, 0, 1});
    const Rgba8 solid{10, 60, 200, 255}, half{90, 30, 0, 128};
    b.show(id, [&](uint32_t x, uint32_t) { return x < kSide / 2 ? solid : half; });
    b.draw();
    const Vec4 red = working_colour({1, 0, 0, 1}), green = working_colour({0, 1, 0, 1});
    b.check(20, 40, working(solid));
    b.check(44, 40, over(working(half), red));
    b.check(44, 32, working(half));
    b.check(20, 24, green);
    b.check(44, 24, green);
    b.check(8, 40, red);
    b.check(8, 32, kNothing);
    gpu::exchange_image("node-picture", b.pixels, kSize);
}

TEST_CASE("node picture: one pixel of it for each of the screen's is that pixel, and it turns with its entity") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.pictured();
    const auto paint = [](uint32_t x, uint32_t y) { return Rgba8{uint8_t(x * 8), uint8_t(y * 8), 30, 255}; };
    const float half = std::sqrt(0.5f);
    const Quat quarter{0, 0, half, half};
    b.show(id, paint, quarter);
    Placement p = *b.w->get<Placement>(id);
    p.rot = quarter;
    b.w->set(id, p);
    b.draw();
    for (uint32_t i = 0; i < kSide; i += 5) b.check(kSide / 2 + i, kSide / 2 + 3, working(paint(i, 3)));
    p.rot = {0, 0, 1, 0};
    b.w->set(id, p);
    b.draw();
    // A quarter more, clockwise as y points down: its left edge is on top.
    for (uint32_t i = 0; i < kSide; i += 5) b.check(kSide / 2 + kSide - 1 - 3, kSide / 2 + i, working(paint(i, 3)));
}

TEST_CASE("node picture: an entity with a description of its own goes to a node and back without a gap") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.pictured();
    const Hash128 drawn = put(*b.w, ground(gpu::shader(*b.w, "fill"))), missing{12, 34};
    b.w->set(id, kOnIpad);
    b.w->set(id, Bounds{{-8, -8, 0}, {8, 8, 0}});
    b.w->set(id, gputest::Ground{kBlue});
    b.w->set(id, RenderDescription{drawn});
    b.draw_whole();
    b.check(32, 32, kBlue);
    b.w->set(id, kOnNode);
    b.w->set(id, gputest::Ground{kGreen});
    b.draw();
    b.draw();
    b.check(32, 32, kGreen);
    b.show(id, [](uint32_t, uint32_t) { return kWhite; });
    b.draw();
    b.check(32, 32, working(kWhite));
    b.check(18, 18, working(kWhite));
    CHECK(b.result.drawn == 0);
    b.r.scene().let_picture_go(id);
    b.draw();
    b.check(32, 32, kGreen);
    b.show(id, [](uint32_t, uint32_t) { return kWhite; });
    b.draw();
    b.check(32, 32, working(kWhite));
    // It comes back with a description that isn't here yet.
    b.w->set(id, RenderDescription{missing});
    b.w->set(id, kOnIpad);
    b.draw();
    b.check(32, 32, working(kWhite));
    b.w->set(id, RenderDescription{drawn});
    b.draw();
    b.check(32, 32, kGreen);
    b.check(18, 18, kNothing);
    CHECK_FALSE(b.r.scene().picture(id));
}

TEST_CASE("node picture: one with a description that this device never drew shows its plain look until the first picture, and again once there is none") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.stroke({{4, 32}, {60, 32}}, {1, 0, 0, 1});
    b.w->set(id, gputest::Ground{kBlue});
    b.w->set(id, RenderDescription{put(*b.w, ground(gpu::shader(*b.w, "fill")))});
    b.w->set(id, kOnNode);
    const Vec4 red = working_colour({1, 0, 0, 1});
    b.draw();
    b.check(32, 32, red);
    CHECK(b.result.drawn == 0);
    b.show(id, [](uint32_t, uint32_t) { return kWhite; });
    b.draw();
    b.check(8, 8, working(kWhite));
    b.check(32, 32, kNothing);
    b.r.scene().let_picture_go(id);
    b.draw();
    b.check(32, 32, red);
    // It comes to this device from a picture, which stays while its shader is compiled.
    b.show(id, [](uint32_t, uint32_t) { return kWhite; });
    b.draw();
    b.w->set(id, kOnIpad);
    b.draw();
    b.check(8, 8, working(kWhite));
    b.draw_whole();
    CHECK(b.result.drawn == 1);
    b.check(32, 32, kBlue);
    CHECK_FALSE(b.r.scene().picture(id));
}

TEST_CASE("node picture: one with only a description shows the area until the first picture, and nothing of it behind that") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.pictured();
    b.w->set(id, Bounds{{-16, -16, 0}, {16, 16, 0}});
    b.w->set(id, gputest::Ground{kBlue});
    b.w->set(id, RenderDescription{put(*b.w, ground(gpu::shader(*b.w, "fill")))});
    b.draw();
    b.check(32, 32, working_colour(kPlainLook));
    b.check(8, 8, kNothing);
    b.show(id, [](uint32_t x, uint32_t) { return x < kSide / 2 ? kWhite : Rgba8{0, 0, 0, 0}; });
    b.draw();
    b.check(24, 32, working(kWhite));
    b.check(40, 32, kNothing);
}

TEST_CASE("node picture: one that is let go after many frames stays until the entity's image is decoded again") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    Placement at;
    at.pos = {kSize / 4, kSize / 4, 0};
    at.scale = {8, 8, 1};
    const Id id = image::create(*b.w, kRedPng, sizeof(kRedPng), at, b.lib.root());
    b.w->set(id, kOnNode);
    b.draw_whole();
    const Vec4 red = working_colour({1, 0, 0, 1});
    b.check(32, 32, red);
    b.show(id, [](uint32_t, uint32_t) { return kWhite; });
    for (uint64_t i = 0; i <= kKeepRenderings + 1; ++i) b.draw();
    b.check(32, 32, working(kWhite));
    b.r.scene().let_picture_go(id);
    b.draw();
    b.check(32, 32, working(kWhite));
    load_all(*b.w);
    b.draw();
    b.check(32, 32, red);
    CHECK_FALSE(b.r.scene().picture(id));
}

TEST_CASE("node picture: one of a model stays until this device can draw the model, so no frame shows what is behind it") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    SceneShaders shaders;
    shaders.models = put(*b.w, model_description(gpu::library_shader(*b.w, "model")));
    b.w->set(b.w->create(), shaders);
    const std::vector<std::byte> file = gltf::glb({gltf::rectangle({-16, -16}, {16, 16}, 0, gltf::colour("1,0,0,1"))});
    Placement at;
    at.pos = {kSize / 2, kSize / 2, 0};
    const Id id = model::create(*b.w, file.data(), file.size(), at, b.lib.root());
    b.w->set(id, kOnNode);
    b.w->set(id, StreamSink{b.w->create()});
    load_all(*b.w);
    b.draw();
    b.show(id, [](uint32_t, uint32_t) { return kWhite; });
    b.draw();
    b.check(32, 32, working(kWhite));
    b.w->set(id, kOnIpad);
    b.r.scene().let_picture_go(id);
    b.draw();
    b.check(32, 32, working(kWhite));
    CHECK(b.result.drawn == 0);
    for (int i = 0; b.r.scene().picture(id) && i < 100; ++i) {
        load_all(*b.w);
        b.draw();
        CHECK(b.pixels[(32 * kSize + 32) * 4 + 3] == doctest::Approx(1));
    }
    CHECK_FALSE(b.r.scene().picture(id));
    CHECK(b.result.drawn == 1);
    const float* shown = &b.pixels[(32 * kSize + 32) * 4];
    CHECK(shown[0] > 3 * shown[1]);
}

TEST_CASE("node picture: a texture written again is what the next frame shows") {
    Device* d = drawing_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.pictured();
    b.show(id, [](uint32_t, uint32_t) { return kWhite; });
    b.draw();
    b.check(32, 32, working(kWhite));
    b.show(id, [](uint32_t, uint32_t) { return kBlack; });
    b.draw();
    b.check(32, 32, working(kBlack));
}
