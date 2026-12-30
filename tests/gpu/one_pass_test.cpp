#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/render/renderer.hpp"
#include "gltf.hpp"
#include "gpu/faulty_device.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "stb_image_write.h"
#include "test_world.hpp"

// What follows each other in draw order onto the same textures is one render pass and looks as if it weren't, on every backend.
namespace onepasstest {
struct Colour {
    dv::Vec4 rgba;
};
} // namespace onepasstest

DV_FIELDS(onepasstest::Colour, rgba)

using namespace dv;
using namespace dv::render;

namespace {

constexpr uint32_t kSide = 64;
constexpr const char *kRed = "1,0,0,1", *kGreen = "0,1,0,1", *kBlue = "0,0,1,1";
constexpr Vec4 kRedCard{1, 0, 0, 1}, kGreenCard{0, 1, 0, 1};
const ViewParams kWhole{{kSide / 2, kSide / 2, 0}, 1, {kSide, kSide}, 1};

struct Board {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    gputest::FaultyDevice device;
    DeviceHandle target = device.create_texture({kSide, kSide, kWorkingFormat, kUseAttachment | kUseSampled});
    std::unique_ptr<Renderer> renderer;

    explicit Board(Device& d) : device(d) {
        lib.open();
        SceneShaders shaders;
        shaders.models = put(*w, model_description(gpu::library_shader(*w, "model")));
        w->set(w->create(), shaders);
        renderer = std::make_unique<Renderer>(*w, device, lib.order());
        renderer->set_scene(put(*w, scene_description(gpu::library_shader(*w, "scene_cull"), gpu::library_shader(*w, "scene"), renderer->scene().kinds())));
    }
    ~Board() {
        renderer.reset();
        device.destroy(target);
        CHECK(gpu::problems() == "");
    }
    // Turned to the side by so many degrees.
    Id model(const std::vector<std::byte>& file, Vec3d at, float degrees = 0) {
        const float half = degrees * std::numbers::pi_v<float> / 360;
        Placement p;
        p.pos = at;
        p.rot = {0, std::sin(half), 0, std::cos(half)};
        const Id id = model::create(*w, file.data(), file.size(), p, lib.root());
        load_all(*w);
        return id;
    }
    // Until its shape is made, and nothing of that is on the device yet.
    void replace(Id id, const std::vector<std::byte>& file) {
        model::Model m = *w->get<model::Model>(id);
        const Hash128 before = m.mesh;
        m.file = w->payloads().put(file.data(), file.size(), w->step_number());
        w->set(id, m);
        for (int i = 0; i < 10000 && w->get<model::Model>(id)->mesh == before; ++i) {
            w->step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(w->get<model::Model>(id)->mesh != before);
        w->step();
    }
    Id card(Hash128 look, Vec3d at, Vec4 rgba = kGreenCard) {
        const Id id = w->create(lib.root());
        Placement p;
        p.pos = at;
        w->set(id, p);
        w->set(id, Bounds{{-8, -8, 0}, {8, 8, 0}});
        w->set(id, onepasstest::Colour{rgba});
        look_like(id, look);
        return id;
    }
    void look_like(Id id, Hash128 look) {
        w->set(id, RenderDescription{look});
        w->step();
    }
    void stroke(float y) {
        std::vector<ink::Sample> path(41);
        for (size_t i = 0; i < path.size(); ++i) {
            path[i].x = 4 + float(i) * 1.4f;
            path[i].y = y;
            path[i].t = float(i) * 8;
        }
        ink::Brush brush;
        brush.size = 4;
        ink::create(*w, path, brush, {}, Placement{}, lib.root());
        w->step();
    }
    void render(const RenderOptions& options = {}) {
        for (const Refusal& r : render_whole(*w, *renderer, kWhole, target, kSide, kSide, options).refused) FAIL_CHECK("refused: " << r.reason);
    }
    // One frame's pixels, with what is here by then.
    std::vector<std::byte> frame() {
        renderer->render(kWhole, target, kSide, kSide);
        return pixels();
    }
    // How many render passes draw the board, without the one that clears it.
    int passes() {
        render();
        device.render_passes = 0;
        render();
        return device.render_passes - 1;
    }
    std::vector<std::byte> pixels() {
        std::vector<std::byte> bytes;
        REQUIRE(device.read_texture(target, bytes));
        return bytes;
    }
    // The same as when all are drawn, but each in a pass of its own.
    std::vector<std::byte> apart(const std::vector<Id>& ids) {
        for (const Id id : ids) {
            RenderOptions alone;
            alone.only = id;
            alone.clear = id == ids.front();
            render(alone);
        }
        return pixels();
    }
};

// Which light a pixel shows most of.
char colour_at(const std::vector<std::byte>& pixels, uint32_t x, uint32_t y) {
    uint16_t half[4];
    std::memcpy(half, pixels.data() + (size_t(y) * kSide + x) * sizeof(half), sizeof(half));
    const float r = from_half(half[0]), g = from_half(half[1]), b = from_half(half[2]);
    return from_half(half[3]) == 0 ? '.' : r > g && r > b ? 'r' : g > b ? 'g' : 'b';
}

float red_at(const std::vector<std::byte>& pixels, uint32_t x, uint32_t y) {
    uint16_t half;
    std::memcpy(&half, pixels.data() + (size_t(y) * kSide + x) * 4 * sizeof(half), sizeof(half));
    return from_half(half);
}

// The Metal run compares its picture with lavapipe's of this name.
void exchange(const std::string& name, const std::vector<std::byte>& pixels) {
    std::vector<float> rgba(pixels.size() / sizeof(uint16_t));
    for (size_t i = 0; i < rgba.size(); ++i) {
        uint16_t half;
        std::memcpy(&half, pixels.data() + i * sizeof(half), sizeof(half));
        rgba[i] = from_half(half);
    }
    gpu::exchange_image(name, rgba, kSide);
}

std::vector<std::byte> ball(float radius, const char* rgba, const char* more = "") { return gltf::glb({gltf::ball({0, 0, 0}, radius, true, gltf::colour(rgba, more))}); }

// A square around the origin that far towards the viewer.
gltf::Part square(float half, float near, const std::string& material) { return gltf::rectangle({-half, -half}, {half, half}, near, material); }

// Green, and so large that a shape is ready some frames before it is decoded.
std::vector<unsigned char> large_picture() {
    constexpr int kWide = 2048;
    std::vector<uint8_t> rgba;
    for (int i = 0; i < kWide * kWide; ++i) rgba.insert(rgba.end(), {0, 255, 0, 255});
    std::vector<unsigned char> out;
    const auto take = [](void* to, void* data, int n) {
        const auto* from = static_cast<const unsigned char*>(data);
        static_cast<std::vector<unsigned char>*>(to)->insert(static_cast<std::vector<unsigned char>*>(to)->end(), from, from + n);
    };
    stbi_write_png_to_func(take, &out, kWide, kWide, 4, rgba.data(), kWide * 4);
    return out;
}

Resource from_world(const char* name, Kind kind, Source source, const char* type = "") {
    Resource r;
    r.name = name;
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    r.world.type = type;
    return r;
}

// A card that an agent draws as the library draws a model: onto the board, with a depth texture that it clears.
Description card_look(World& w, const char* fragment = "color_fragment") {
    enum : uint32_t { kTarget, kView, kElement, kColour, kDepth };
    Resource depth;
    depth.name = "depth";
    depth.kind = Kind::Texture;
    depth.format = Format::Depth32Float;
    Description d;
    d.resources = {from_world("target", Kind::Texture, Source::Target), from_world("view", Kind::Buffer, Source::View), from_world("element", Kind::Buffer, Source::Element),
                   from_world("color", Kind::Buffer, Source::Component, Reflect<onepasstest::Colour>::name), depth};
    Pipeline p;
    p.shader = gpu::shader(w, "one_pass");
    p.vertex = "card_vertex";
    p.fragment = fragment;
    p.topology = Topology::TriangleStrip;
    p.depth = Depth::TestWrite;
    d.pipelines = {p};
    Command draw;
    draw.pipeline = 0;
    draw.binds = {{"view", kView}, {"element", kElement}, {"color", kColour}};
    draw.count[0] = Count::of(4);
    Pass pass;
    pass.name = "card";
    pass.color = {{kTarget, Load::Keep, {}}};
    pass.depth = {kDepth, Load::Clear, {1, 0, 0, 0}};
    pass.commands = {draw};
    d.passes = {pass};
    return d;
}

Description without_depth(Description d) {
    d.passes[0].depth = {};
    d.pipelines[0].depth = Depth::Off;
    d.resources.pop_back();
    return d;
}

// One whose second pass, without a depth, shows only where the first has drawn one.
Description depth_reading_look(World& w) {
    Description d = card_look(w);
    Pipeline p = d.pipelines[0];
    p.fragment = "seen_fragment";
    p.depth = Depth::Off;
    d.pipelines.push_back(p);
    Pass seen = d.passes[0];
    seen.name = "seen";
    seen.commands[0].pipeline = 1;
    seen.commands[0].binds.push_back({"card_depth", seen.depth.resource});
    seen.depth = {};
    d.passes.push_back(seen);
    REQUIRE(validate(d) == "");
    return d;
}

// One that shows the colour that its compute pass has put into a buffer.
Description computed_look(World& w, Origin origin) {
    Description d = card_look(w, "kept_fragment");
    Resource kept;
    kept.name = "kept";
    kept.origin = origin;
    kept.bytes = sizeof(Vec4);
    const uint32_t at = uint32_t(d.resources.size());
    d.resources.push_back(kept);
    d.passes[0].commands[0].binds[2] = {"kept", at};
    Pipeline p;
    p.shader = d.pipelines[0].shader;
    p.compute = "keep_color";
    d.pipelines.push_back(p);
    Command keep;
    keep.action = Action::Dispatch;
    keep.pipeline = 1;
    keep.binds = {{"color", 3}, {"kept_out", at}};
    keep.count[0] = Count::of(1);
    Pass pass;
    pass.name = "keep";
    pass.kind = PassKind::Compute;
    pass.commands = {keep};
    d.passes.insert(d.passes.begin(), pass);
    REQUIRE(validate(d) == "");
    return d;
}

Device* scene_device() { return gpu::draws_scenes() ? gpu::device() : nullptr; }

} // namespace

TEST_CASE("one pass: thirty models beside each other are one, byte for byte as each in a pass of its own, and a stroke between two splits them") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    std::vector<Id> ids;
    for (int i = 0; i < 30; ++i) ids.push_back(b.model(ball(4, i % 2 ? kRed : kGreen), {double(6 + i % 6 * 10), double(6 + i / 6 * 10), 0}));
    CHECK(b.passes() == 1);
    const std::vector<std::byte> together = b.pixels();
    CHECK((b.apart(ids) == together));
    b.stroke(26);
    CHECK(b.passes() == 2);
    b.model(ball(4, kBlue), {26, 26, 0});
    CHECK(b.passes() == 3);
    const std::vector<std::byte> all = b.pixels();
    exchange("one-pass-stroke", all);
    CHECK(colour_at(all, 6, 23) == 'g');
    CHECK(colour_at(all, 26, 26) == 'b');
}

TEST_CASE("one pass: a model that meets another in the pass begins the next one, so draw order decides who is in front, byte for byte as before") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const std::vector<Id> ids{b.model(ball(12, kRed), {24, 28, 0}), b.model(ball(12, "0,1,0,0.5", R"(,"alphaMode":"BLEND")"), {40, 26, 0}, 20), b.model(ball(12, kBlue), {36, 36, 0}, 45),
                              b.model(ball(4, kRed), {59, 59, 0})};
    CHECK(b.passes() == 3);
    const std::vector<std::byte> together = b.pixels();
    exchange("one-pass-overlap", together);
    // Red is nearer to the viewer there, and blue is drawn later.
    CHECK(colour_at(together, 28, 31) == 'b');
    CHECK(colour_at(together, 18, 26) == 'r');
    CHECK(colour_at(together, 44, 20) == 'g');
    CHECK(colour_at(together, 59, 59) == 'r');
    CHECK((b.apart(ids) == together));
}

TEST_CASE("one pass: an agent's look that clears a depth as a model's does shares it; one without bounds, without a depth or that reads it afterwards doesn't") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    b.model(ball(8, kRed), {12, 32, 0});
    const Id card = b.card(put(*b.w, card_look(*b.w)), {32, 32, 0});
    b.model(ball(8, kBlue), {52, 32, 0});
    const auto looks_right = [&] {
        const std::vector<std::byte> p = b.pixels();
        CHECK(colour_at(p, 12, 32) == 'r');
        CHECK(colour_at(p, 32, 32) == 'g');
        CHECK(colour_at(p, 52, 32) == 'b');
    };
    CHECK(b.passes() == 1);
    looks_right();
    b.look_like(card, put(*b.w, without_depth(card_look(*b.w))));
    CHECK(b.passes() == 3);
    looks_right();
    b.look_like(card, put(*b.w, depth_reading_look(*b.w)));
    CHECK(b.passes() == 4);
    looks_right();
    b.look_like(card, put(*b.w, card_look(*b.w)));
    b.w->remove<Bounds>(card);
    b.w->step();
    CHECK(b.passes() == 3);
    looks_right();
}

TEST_CASE("one pass: while a new file is on its way, a model still drawn in its old shape hides none that is drawn later, also outside its new bounds") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id wide = b.model(gltf::glb({square(20, 100, gltf::colour(kRed))}), {24, 32, 0});
    b.model(gltf::glb({square(6, -100, gltf::colour(kBlue))}), {38, 32, 0});
    b.render();
    b.replace(wide, gltf::glb({square(4, 0, R"({"pbrMetallicRoughness":{"metallicFactor":0,"baseColorTexture":{"index":0}}})")}, {large_picture()}));
    REQUIRE(b.w->get<Bounds>(wide)->max.x == 4);
    int frames = 0;
    for (char seen = 'r'; seen == 'r' && frames < 10000; ++frames) {
        const std::vector<std::byte> p = b.frame();
        seen = colour_at(p, 8, 32);
        INFO("frame " << frames << " shows " << seen);
        REQUIRE(colour_at(p, 38, 32) == 'b');
        b.w->step();
    }
    CHECK(frames > 1);
    b.render();
    const std::vector<std::byte> after = b.pixels();
    CHECK(colour_at(after, 8, 32) == '.');
    CHECK(colour_at(after, 24, 32) == 'g');
    CHECK(colour_at(after, 38, 32) == 'b');
}

TEST_CASE("one pass: while a new look is being compiled, what is still drawn by the one before hides none that is drawn later, also outside its new bounds") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id card = b.card(put(*b.w, card_look(*b.w)), {24, 32, 0}, kRedCard);
    b.model(gltf::glb({square(8, -100, gltf::colour(kBlue))}), {36, 32, 0});
    b.render();
    b.device.hold_compiling();
    b.w->set(card, RenderDescription{put(*b.w, without_depth(card_look(*b.w))), {2, 2}});
    b.w->step();
    REQUIRE(b.w->get<Bounds>(card)->max.x == 2);
    for (int beside = 0, frames = 0; beside < 3 && frames < 10000; beside += b.device.compiles_held > 0, ++frames) {
        const std::vector<std::byte> p = b.frame();
        INFO("frame " << frames);
        REQUIRE(colour_at(p, 18, 32) == 'r');
        REQUIRE(colour_at(p, 30, 32) == 'b');
        b.w->step();
    }
    CHECK(b.device.compiles_held > 0);
    b.device.let_go();
    b.render();
    CHECK_FALSE(b.device.held_too_long);
}

TEST_CASE("one pass: looks without a depth share it with each other and with the strokes between them") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Hash128 flat = put(*b.w, without_depth(card_look(*b.w)));
    b.card(flat, {20, 32, 0}, kRedCard);
    b.stroke(32);
    b.card(flat, {44, 32, 0});
    CHECK(b.passes() == 1);
    const std::vector<std::byte> all = b.pixels();
    exchange("one-pass-flat", all);
    CHECK(colour_at(all, 20, 26) == 'r');
    CHECK(colour_at(all, 20, 32) != 'r');
    CHECK(colour_at(all, 44, 32) == 'g');
}

TEST_CASE("one pass: the area of a look that isn't there shares it with looks without a depth, and splits those with one only until its own is there") {
    Device* d = scene_device();
    if (!d) return;
    for (const bool deep : {false, true}) {
        INFO("with a depth: " << deep);
        Board b(*d);
        const Hash128 look = put(*b.w, deep ? card_look(*b.w) : without_depth(card_look(*b.w)));
        b.card(look, {12, 32, 0}, kRedCard);
        const Id between = b.card(content_hash("to come", 7), {32, 32, 0});
        b.card(look, {52, 32, 0});
        render_whole(*b.w, *b.renderer, kWhole, b.target, kSide, kSide);
        b.device.render_passes = 0;
        const std::vector<std::byte> all = b.frame();
        // With the one that clears the board.
        CHECK(b.device.render_passes == (deep ? 4 : 2));
        CHECK(colour_at(all, 12, 32) == 'r');
        CHECK(red_at(all, 32, 32) == doctest::Approx(working_colour(kPlainLook).x).epsilon(0.002));
        CHECK(colour_at(all, 52, 32) == 'g');
        b.look_like(between, look);
        CHECK(b.passes() == 1);
    }
}

TEST_CASE("one pass: what one entity computes isn't what those before it draw, also where both use the same passing buffer") {
    Device* d = scene_device();
    if (!d) return;
    for (const bool own_buffer : {true, false}) {
        Board b(*d);
        const Hash128 look = put(*b.w, computed_look(*b.w, own_buffer ? Origin::Persistent : Origin::Transient));
        b.card(look, {20, 32, 0}, kRedCard);
        b.card(look, {44, 32, 0});
        CHECK(b.passes() == (own_buffer ? 1 : 2));
        const std::vector<std::byte> both = b.pixels();
        CHECK(colour_at(both, 20, 32) == 'r');
        CHECK(colour_at(both, 44, 32) == 'g');
    }
}
