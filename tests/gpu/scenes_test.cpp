#include <doctest/doctest.h>

#include <hb-raster.h>
#include <hb.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <thread>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/renderer.hpp"
#include "gpu/faulty_device.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "slow_files.hpp"
#include "test_world.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// Scenes every backend draws alike: Vulkan on lavapipe, and Metal on the macOS runner, which must match lavapipe.
namespace gputest {
// A premultiplied colour an element is filled with, read by the fill shader as a component.
struct Tint {
    dv::Vec4 rgba;
};
// The same colour, held in a payload.
struct Palette {
    dv::Hash128 colors;
};
} // namespace gputest

DV_FIELDS(gputest::Tint, rgba)
DV_FIELDS(gputest::Palette, colors)
DV_DELIVERY(gputest::Palette, ::dv::Delivery::Pushed, colors)

using namespace dv;
using namespace dv::render;

namespace {

constexpr uint32_t kSize = 64;
constexpr float kHalfTolerance = 1e-3f;

// The device, when this run draws scenes; otherwise the scenes are skipped.
Device* scene_device() { return gpu::draws_scenes() ? gpu::device() : nullptr; }

Resource world_resource(std::string name, Kind kind, Source source, std::string type = {}) {
    Resource r;
    r.name = std::move(name);
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    r.world.type = std::move(type);
    return r;
}

// Fills the element's bounds with a colour from `color`, blended over what is drawn.
Description fill(Hash128 shader, Resource color, Cull cull = Cull::None) {
    Description d;
    d.resources = {world_resource("target", Kind::Texture, Source::Target), world_resource("view", Kind::Buffer, Source::View),
                   world_resource("element", Kind::Buffer, Source::Element), std::move(color)};
    Pipeline p;
    p.shader = shader;
    p.vertex = "bounds_vertex";
    p.fragment = "solid_fragment";
    p.topology = Topology::TriangleStrip;
    p.cull = cull;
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

struct Scene {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Hash128 shader;
    Hash128 tinted;
    // The GPU scene's shaders, once a test draws strokes, text or images through it.
    Hash128 scene_cull, scene_draw;
    void use_gpu_scene() {
        scene_cull = gpu::library_shader(*w, "scene_cull");
        scene_draw = gpu::library_shader(*w, "scene");
    }
    Scene() {
        lib.open();
        shader = gpu::shader(*w, "fill");
        tinted = put(*w, fill(shader, world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint")));
    }
    Id square(Vec3d at, float half, Vec4 rgba, int32_t layer = 0, Hash128 description = {}) {
        Id id = w->create(lib.root());
        Placement p;
        p.pos = at;
        p.layer = layer;
        w->set(id, p);
        w->set(id, Bounds{{-half, -half, 0}, {half, half, 0}});
        w->set(id, gputest::Tint{rgba});
        w->set(id, RenderDescription{description ? description : tinted});
        return id;
    }
};

// The board from (0, 0) to (kSize, kSize) on a kSize x kSize target, one pixel per board unit.
ViewParams unit_view() { return {{kSize / 2.0, kSize / 2.0, 0}, 1, {float(kSize), float(kSize)}, 1}; }

struct Image {
    std::vector<float> rgba;
    uint32_t width = 0;
    Vec4 at(uint32_t x, uint32_t y) const {
        const float* p = &rgba[(size_t(y) * width + x) * 4];
        return {p[0], p[1], p[2], p[3]};
    }
};

// Draws the scene and hands its image to the exchange under name; without result, every element must draw.
Image draw(Scene& s, Device& d, const ViewParams& view, const std::string& name, RenderResult* result = nullptr) {
    DeviceHandle target = d.create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    Renderer r(*s.w, d, s.lib.order());
    if (s.scene_draw) r.set_scene(put(*s.w, scene_description(s.scene_cull, s.scene_draw, r.scene().kinds())));
    const RenderResult res = render_whole(*s.w, r, view, target, kSize, kSize);
    if (result) *result = res;
    else
        for (const Refusal& refused : res.refused) FAIL_CHECK("refused: " << refused.reason);
    std::vector<std::byte> bytes;
    REQUIRE(d.read_texture(target, bytes));
    d.destroy(target);
    Image img;
    img.width = kSize;
    img.rgba.resize(bytes.size() / 2);
    for (size_t i = 0; i < img.rgba.size(); ++i) {
        uint16_t h;
        std::memcpy(&h, bytes.data() + i * 2, 2);
        img.rgba[i] = from_half(h);
    }
    gpu::exchange_image(name, img.rgba, img.width);
    return img;
}

Image read_image(Device& d, DeviceHandle target) {
    std::vector<std::byte> bytes;
    REQUIRE(d.read_texture(target, bytes));
    Image img;
    img.width = kSize;
    img.rgba.resize(bytes.size() / 2);
    for (size_t i = 0; i < img.rgba.size(); ++i) {
        uint16_t h;
        std::memcpy(&h, bytes.data() + i * 2, 2);
        img.rgba[i] = from_half(h);
    }
    return img;
}

void check_pixel(const Image& img, uint32_t x, uint32_t y, Vec4 want) {
    Vec4 got = img.at(x, y);
    INFO("pixel " << x << "," << y << " is " << got.x << " " << got.y << " " << got.z << " " << got.w);
    CHECK(std::abs(got.x - want.x) < kHalfTolerance);
    CHECK(std::abs(got.y - want.y) < kHalfTolerance);
    CHECK(std::abs(got.z - want.z) < kHalfTolerance);
    CHECK(std::abs(got.w - want.w) < kHalfTolerance);
}

// A pixel of an 8-bit sRGB picture: the step of the sRGB curve that its texture holds, which a GPU may read a fraction of a step off.
void check_picture_pixel(const Image& img, uint32_t x, uint32_t y, const uint8_t* rgba) {
    const std::vector<std::byte> px = srgb8_to_working(std::span(rgba, 4), 1);
    const Vec4 got = img.at(x, y);
    INFO("pixel " << x << "," << y << " is " << got.x << " " << got.y << " " << got.z << " " << got.w);
    const auto step = [](float light) { return int(srgb().code(std::clamp(light, 0.f, 1.f))); };
    CHECK(step(got.x) == int(px[0]));
    CHECK(step(got.y) == int(px[1]));
    CHECK(step(got.z) == int(px[2]));
    CHECK(std::abs(got.w - float(px[3]) / 255) < kHalfTolerance);
}

bool same_pixel(const Image& img, uint32_t x, uint32_t y, Vec4 want) {
    Vec4 got = img.at(x, y);
    return std::abs(got.x - want.x) < kHalfTolerance && std::abs(got.y - want.y) < kHalfTolerance && std::abs(got.z - want.z) < kHalfTolerance &&
           std::abs(got.w - want.w) < kHalfTolerance;
}

void check_clean() {
    std::string p = gpu::problems();
    INFO(p);
    CHECK(p.empty());
}

// An element drawn by a compute description; the description's hash names its persistent resources.
struct Computed {
    Id id;
    Hash128 description;
};

Computed compute_element(Scene& s, Description d) {
    REQUIRE(validate(d).empty());
    Hash128 h = put(*s.w, d);
    return {s.square({16, 16, 0}, 8, Vec4{}, 0, h), h};
}

constexpr Vec4 kClear{0, 0, 0, 0};
constexpr Vec4 kBlue{0, 0, 1, 1};
constexpr Vec4 kHalfRed{0.5f, 0, 0, 0.5f};
constexpr Vec4 kRedOverBlue{0.5f, 0, 0.5f, 1};

} // namespace

TEST_CASE("scene: an element fills its bounds on a transparent board") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.square({16, 16, 0}, 8, kBlue);
    s.w->step();
    Image img = draw(s, *d, unit_view(), "fill-bounds");
    check_pixel(img, 8, 8, kBlue);
    check_pixel(img, 23, 23, kBlue);
    check_pixel(img, 7, 8, kClear);
    check_pixel(img, 24, 23, kClear);
    check_pixel(img, 40, 40, kClear);
    check_clean();
}

TEST_CASE("scene: premultiplied colours blend Over in layer order, whatever order elements were made in") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.square({24, 24, 0}, 8, kHalfRed, 1);
    s.square({16, 16, 0}, 8, kBlue, 0);
    s.w->step();
    Image img = draw(s, *d, unit_view(), "blend-layers");
    check_pixel(img, 10, 10, kBlue);
    check_pixel(img, 20, 20, kRedOverBlue);
    check_pixel(img, 30, 30, kHalfRed);
    check_clean();
}

TEST_CASE("scene: within a layer, elements made later draw on top") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.square({16, 16, 0}, 8, kBlue);
    s.square({24, 24, 0}, 8, kHalfRed);
    s.w->step();
    check_pixel(draw(s, *d, unit_view(), "made-later"), 20, 20, kRedOverBlue);
}

TEST_CASE("scene: a board point lands on the pixel the input convention gives, near and far from the origin") {
    Device* d = scene_device();
    if (!d) return;
    int n = 0;
    for (Vec3d camera : {Vec3d{3.25, -7.5, 0}, Vec3d{1e7, -3e6, 0}}) {
        ViewParams view{camera, 2.f, {kSize / 2.f, kSize / 2.f}, 2.f};
        Scene s;
        Vec3d point = board_of(view, {20.5f, 41.5f});
        Vec2 pixel = pixel_of(view, point);
        CHECK(pixel.x == doctest::Approx(20.5));
        CHECK(pixel.y == doctest::Approx(41.5));
        s.square(point, 0.125f, kBlue);
        s.w->step();
        Image img = draw(s, *d, view, "board-point-" + std::to_string(n++));
        check_pixel(img, 20, 41, kBlue);
        check_pixel(img, 19, 41, kClear);
        check_pixel(img, 21, 41, kClear);
        check_pixel(img, 20, 40, kClear);
        check_pixel(img, 20, 42, kClear);
    }
    check_clean();
}

TEST_CASE("scene: elements outside the view are not drawn") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Id inside = s.square({16, 16, 0}, 8, kBlue);
    s.square({500, 500, 0}, 8, kBlue);
    s.w->step();
    Renderer r(*s.w, *d, s.lib.order());
    CHECK(r.visible(unit_view()) == std::vector<Id>{inside});
}

TEST_CASE("scene: a payload is bound through the bytes view") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Resource color = world_resource("color", Kind::Buffer, Source::Payload, "gputest::Palette");
    color.world.field = "colors";
    color.world.view = "bytes";
    Hash128 from_payload = put(*s.w, fill(s.shader, color));
    Id id = s.square({16, 16, 0}, 8, kClear, 0, from_payload);
    Vec4 green{0, 1, 0, 1};
    s.w->set(id, gputest::Palette{s.w->payloads().put(&green, sizeof(green), s.w->step_number())});
    s.w->step();
    check_pixel(draw(s, *d, unit_view(), "payload-bytes"), 16, 16, green);
    check_clean();
}

TEST_CASE("scene: an element the device cannot draw is refused by name and the others are still drawn") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Resource color = world_resource("color", Kind::Buffer, Source::Payload, "gputest::Palette");
    color.world.field = "colors";
    color.world.view = "dv.unknown";
    Hash128 unknown_view = put(*s.w, fill(s.shader, color));
    Id refused = s.square({40, 40, 0}, 8, kBlue, 0, unknown_view);
    s.w->set(refused, gputest::Palette{});
    s.square({16, 16, 0}, 8, kBlue);
    s.w->step();
    RenderResult result;
    Image img = draw(s, *d, unit_view(), "refused", &result);
    CHECK(result.drawn == 1);
    REQUIRE(result.refused.size() == 1);
    CHECK(result.refused[0].element == refused);
    CHECK(result.refused[0].reason == "this device has no payload view dv.unknown");
    check_pixel(img, 16, 16, kBlue);
    check_pixel(img, 40, 40, kClear);
}

TEST_CASE("scene: a persistent buffer keeps what a compute pass wrote, from one rendering to the next") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Description count;
    Resource counter;
    counter.name = "counter";
    counter.origin = Origin::Persistent;
    counter.bytes = 16;
    count.resources = {counter};
    Pipeline p;
    p.shader = s.shader;
    p.compute = "count_compute";
    count.pipelines = {p};
    Command dispatch;
    dispatch.action = Action::Dispatch;
    dispatch.pipeline = 0;
    dispatch.binds = {{"counter", 0}};
    dispatch.count[0] = Count::target_width(64);
    Pass pass;
    pass.name = "count";
    pass.kind = PassKind::Compute;
    pass.commands = {dispatch};
    count.passes = {pass};
    Computed c = compute_element(s, count);
    s.w->step();

    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d, s.lib.order());
    for (int i = 0; i < 2; ++i) CHECK(render_whole(*s.w, r, unit_view(), target, kSize, kSize).drawn == 1);
    DeviceHandle buffer = r.persistent(c.id, c.description, "counter");
    REQUIRE(buffer != kNoHandle);
    std::vector<std::byte> out;
    REQUIRE(d->read_buffer(buffer, 0, 4, out));
    uint32_t n;
    std::memcpy(&n, out.data(), 4);
    CHECK(n == 2 * kSize);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: a draw reads what a compute pass wrote, as its indirect counts and as data in the same pass") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Description counted;
    Resource args;
    args.name = "args";
    args.bytes = 16;
    counted.resources = {world_resource("target", Kind::Texture, Source::Target), world_resource("view", Kind::Buffer, Source::View),
                         world_resource("element", Kind::Buffer, Source::Element),
                         world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint"), args};
    Hash128 shader = gpu::shader(*s.w, "indirect");
    Pipeline write;
    write.shader = shader;
    write.compute = "write_args";
    Pipeline quad;
    quad.shader = shader;
    quad.vertex = "args_vertex";
    quad.fragment = "args_fragment";
    quad.topology = Topology::TriangleStrip;
    counted.pipelines = {write, quad};
    Command fill_args;
    fill_args.action = Action::Dispatch;
    fill_args.pipeline = 0;
    fill_args.binds = {{"args_out", 4}};
    fill_args.count[0] = Count::of(1);
    Pass compute;
    compute.name = "args";
    compute.kind = PassKind::Compute;
    compute.commands = {fill_args};
    Command quads;
    quads.pipeline = 1;
    quads.binds = {{"view", 1}, {"element", 2}, {"color", 3}, {"args", 4}};
    quads.indirect = 4;
    Pass pass;
    pass.name = "draw";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {quads};
    counted.passes = {compute, pass};
    REQUIRE(validate(counted).empty());
    s.square({16, 16, 0}, 8, kBlue, 0, put(*s.w, counted));
    s.w->step();
    Image img = draw(s, *d, unit_view(), "indirect-from-compute");
    check_pixel(img, 16, 16, kBlue);
    check_pixel(img, 40, 40, kClear);
    check_clean();
}

TEST_CASE("scene: an image payload is drawn through the image view, in the working space") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    const uint8_t texels[16] = {255, 0, 0, 255, 0, 255, 0, 128, 0, 0, 255, 255, 255, 255, 255, 0};
    int length = 0;
    unsigned char* png = stbi_write_png_to_mem(texels, 2 * 4, 2, 2, 4, &length);
    REQUIRE(png);
    Placement at;
    at.pos = {8, 8, 0};
    at.scale = {8, 8, 1};
    Id id = image::create(*s.w, png, size_t(length), at, s.lib.root());
    STBIW_FREE(png);

    Description shown;
    Resource image = world_resource("image", Kind::Texture, Source::Payload, "dv::image::Image");
    image.world.field = "encoded";
    image.world.view = kImageView;
    Resource pixels;
    pixels.name = "pixels";
    pixels.kind = Kind::Sampler;
    pixels.origin = Origin::Constant;
    pixels.filter = Filter::Nearest;
    shown.resources = {world_resource("target", Kind::Texture, Source::Target), world_resource("view", Kind::Buffer, Source::View),
                       world_resource("element", Kind::Buffer, Source::Element), image, pixels};
    Pipeline p;
    p.shader = gpu::shader(*s.w, "image");
    p.vertex = "image_vertex";
    p.fragment = "image_fragment";
    p.topology = Topology::TriangleStrip;
    shown.pipelines = {p};
    Command quad;
    quad.pipeline = 0;
    quad.binds = {{"view", 1}, {"element", 2}, {"image", 3}, {"pixels", 4}};
    quad.count[0] = Count::of(4);
    Pass pass;
    pass.name = "image";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {quad};
    shown.passes = {pass};
    s.w->set(id, RenderDescription{put(*s.w, shown)});
    s.w->step();

    Image img = draw(s, *d, unit_view(), "image-payload");
    check_picture_pixel(img, 10, 10, texels);
    check_picture_pixel(img, 20, 10, texels + 4);
    check_picture_pixel(img, 10, 20, texels + 8);
    check_pixel(img, 20, 20, kClear);
    check_pixel(img, 30, 30, kClear);
    check_clean();
}

TEST_CASE("scene: back-face culling keeps one of an element's two faces, the same one on every backend") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Resource tint = world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint");
    s.square({16, 16, 0}, 8, kBlue, 0, put(*s.w, fill(s.shader, tint, Cull::Back)));
    s.square({48, 48, 0}, 8, kBlue, 0, put(*s.w, fill(s.shader, tint, Cull::Front)));
    s.w->step();
    Image img = draw(s, *d, unit_view(), "cull");
    CHECK(same_pixel(img, 16, 16, kBlue) != same_pixel(img, 48, 48, kBlue));
    check_clean();
}

TEST_CASE("scene: shaders keep IEEE floats, NaN and infinity included, as with fast math off") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    const float inputs[4] = {std::numeric_limits<float>::quiet_NaN(), FLT_MAX, 0, 0};
    Resource in;
    in.name = "inputs";
    in.origin = Origin::Constant;
    in.data.resize(sizeof(inputs));
    std::memcpy(in.data.data(), inputs, sizeof(inputs));
    Resource out;
    out.name = "results";
    out.origin = Origin::Persistent;
    out.bytes = sizeof(Vec4);
    Description ieee;
    ieee.resources = {in, out};
    Pipeline p;
    p.shader = gpu::shader(*s.w, "ieee");
    p.compute = "ieee_compute";
    ieee.pipelines = {p};
    Command dispatch;
    dispatch.action = Action::Dispatch;
    dispatch.pipeline = 0;
    dispatch.binds = {{"inputs", 0}, {"results", 1}};
    dispatch.count[0] = Count::of(1);
    Pass pass;
    pass.name = "ieee";
    pass.kind = PassKind::Compute;
    pass.commands = {dispatch};
    ieee.passes = {pass};
    Computed c = compute_element(s, ieee);
    s.w->step();

    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d, s.lib.order());
    CHECK(render_whole(*s.w, r, unit_view(), target, kSize, kSize).drawn == 1);
    std::vector<std::byte> bytes;
    REQUIRE(d->read_buffer(r.persistent(c.id, c.description, "results"), 0, sizeof(Vec4), bytes));
    Vec4 got;
    std::memcpy(&got, bytes.data(), sizeof(got));
    INFO("isnan(NaN), isinf(overflow): " << got.x << " " << got.y);
    CHECK(got.x == 1);
    CHECK(got.y == 1);
    d->destroy(target);
    check_clean();
}

namespace {

// The fill description with one more resource of its own, which it never binds.
Description with_scratch(Scene& s, Resource scratch) {
    Description d = fill(s.shader, world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint"));
    d.resources.push_back(std::move(scratch));
    return d;
}

Resource scratch_buffer(uint64_t bytes) {
    Resource r;
    r.name = "scratch";
    r.bytes = bytes;
    return r;
}

} // namespace

TEST_CASE("scene: a resource the device cannot make refuses its element by name, and the others are drawn") {
    Device* d = scene_device();
    if (!d) return;
    constexpr uint64_t kRefused = 4096;
    gputest::FaultyDevice faulty(*d);
    faulty.refuse_buffer_bytes = kRefused;
    Scene s;
    Id refused = s.square({40, 40, 0}, 8, kBlue, 0, put(*s.w, with_scratch(s, scratch_buffer(kRefused))));
    s.square({16, 16, 0}, 8, kBlue);
    s.w->step();
    RenderResult result;
    Image img = draw(s, faulty, unit_view(), "unmade-resource", &result);
    CHECK(result.drawn == 1);
    REQUIRE(result.refused.size() == 1);
    CHECK(result.refused[0].element == refused);
    CHECK(result.refused[0].reason == "the device could not make 'scratch'");
    check_pixel(img, 16, 16, kBlue);
    check_pixel(img, 40, 40, kClear);
    check_clean();
}

TEST_CASE("scene: a texture larger than the device makes, or more memory than a description may take, is refused before anything is made") {
    Device* d = scene_device();
    if (!d) return;
    constexpr uint32_t kSmallTextures = kSize / 2;
    gputest::FaultyDevice faulty(*d);
    faulty.limits_.texture_size = kSmallTextures;
    Scene s;
    Resource texture;
    texture.name = "scratch";
    texture.kind = Kind::Texture;
    Id wide = s.square({16, 16, 0}, 8, kBlue, 0, put(*s.w, with_scratch(s, texture)));
    Id greedy = s.square({40, 40, 0}, 8, kBlue, 0, put(*s.w, with_scratch(s, scratch_buffer(kMaxDescriptionBytes + 1))));
    s.w->step();
    RenderResult result;
    draw(s, faulty, unit_view(), "over-device-limits", &result);
    CHECK(result.drawn == 0);
    REQUIRE(result.refused.size() == 2);
    for (const Refusal& r : result.refused) {
        if (r.element == wide) CHECK(r.reason == "texture 'scratch' is larger than this device's " + std::to_string(kSmallTextures) + " pixels");
        if (r.element == greedy) CHECK(r.reason == "the description needs more than 512 MB of GPU memory");
    }
    check_clean();
}

TEST_CASE("scene: a rendering the device fails is reported, not fatal, and the next one draws") {
    Device* d = scene_device();
    if (!d) return;
    gputest::FaultyDevice faulty(*d);
    Scene s;
    s.square({16, 16, 0}, 8, kBlue);
    s.w->step();
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    Renderer r(*s.w, faulty, s.lib.order());
    render_whole(*s.w, r, unit_view(), target, kSize, kSize);
    faulty.fail_next_submit = true;
    RenderResult failed = r.render(unit_view(), target, kSize, kSize);
    CHECK(failed.failed == "the device was lost (simulated)");
    CHECK(failed.drawn == 0);
    RenderResult next = r.render(unit_view(), target, kSize, kSize);
    CHECK(next.failed.empty());
    CHECK(next.drawn == 1);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: a persistent texture no pass uses is made without a view, which validation would refuse") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Resource kept;
    kept.name = "scratch";
    kept.kind = Kind::Texture;
    kept.origin = Origin::Persistent;
    s.square({16, 16, 0}, 8, kBlue, 0, put(*s.w, with_scratch(s, kept)));
    s.w->step();
    RenderResult result;
    Image img = draw(s, *d, unit_view(), "unviewed-texture", &result);
    CHECK(result.drawn == 1);
    check_pixel(img, 16, 16, kBlue);
    check_clean();
}

TEST_CASE("scene: counts, indirect ranges and attachment sizes past what the device runs are refused before recording") {
    Device* d = scene_device();
    if (!d) return;
    gputest::FaultyDevice faulty(*d);
    faulty.limits_.dispatch[0] = 1;
    Scene s;
    Description wide_dispatch;
    Resource counter;
    counter.name = "counter";
    counter.origin = Origin::Persistent;
    counter.bytes = 16;
    wide_dispatch.resources = {counter};
    Pipeline count;
    count.shader = s.shader;
    count.compute = "count_compute";
    wide_dispatch.pipelines = {count};
    Command dispatch;
    dispatch.action = Action::Dispatch;
    dispatch.pipeline = 0;
    dispatch.binds = {{"counter", 0}};
    dispatch.count[0] = Count::of(2);
    Pass compute;
    compute.name = "count";
    compute.kind = PassKind::Compute;
    compute.commands = {dispatch};
    wide_dispatch.passes = {compute};
    Id dispatcher = s.square({8, 8, 0}, 4, kClear, 0, put(*s.w, wide_dispatch));

    Description past_end = fill(s.shader, world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint"));
    Resource args;
    args.name = "args";
    args.bytes = 16;
    past_end.resources.push_back(args);
    past_end.passes[0].commands[0].indirect = uint32_t(past_end.resources.size() - 1);
    past_end.passes[0].commands[0].indirect_offset = 4;
    Id overreader = s.square({24, 8, 0}, 4, kBlue, 0, put(*s.w, past_end));

    Description uneven = fill(s.shader, world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint"));
    Resource half;
    half.name = "half";
    half.kind = Kind::Texture;
    half.extent = {true, 0.5f, 0.5f};
    uneven.resources.push_back(half);
    uneven.passes[0].color.push_back({uint32_t(uneven.resources.size() - 1), Load::Keep, {}});
    Id mismatched = s.square({40, 8, 0}, 4, kBlue, 0, put(*s.w, uneven));
    s.square({16, 32, 0}, 8, kBlue);
    s.w->step();

    RenderResult result;
    Image img = draw(s, faulty, unit_view(), "past-device-counts", &result);
    CHECK(result.drawn == 1);
    REQUIRE(result.refused.size() == 3);
    for (const Refusal& r : result.refused) {
        INFO(r.reason);
        if (r.element == dispatcher) CHECK(r.reason == "pass 'count' dispatches more groups than this device runs");
        else if (r.element == overreader) CHECK(r.reason == "pass 'fill' reads indirect counts past the end of their buffer");
        else CHECK((r.element == mismatched && r.reason == "pass 'fill' has attachments of different sizes"));
    }
    check_pixel(img, 16, 32, kBlue);
    check_clean();
}

namespace {

// Counts 64 more each rendering that draws its element, in a persistent buffer.
Hash128 counting(Scene& s) {
    Description count;
    Resource counter;
    counter.name = "counter";
    counter.origin = Origin::Persistent;
    counter.bytes = 16;
    count.resources = {counter};
    Pipeline p;
    p.shader = s.shader;
    p.compute = "count_compute";
    count.pipelines = {p};
    Command dispatch;
    dispatch.action = Action::Dispatch;
    dispatch.pipeline = 0;
    dispatch.binds = {{"counter", 0}};
    dispatch.count[0] = Count::target_width(kSize);
    Pass pass;
    pass.name = "count";
    pass.kind = PassKind::Compute;
    pass.commands = {dispatch};
    count.passes = {pass};
    return put(*s.w, count);
}

uint32_t counted(Device& d, Renderer& r, Id id, Hash128 h) {
    std::vector<std::byte> out;
    if (!d.read_buffer(r.persistent(id, h, "counter"), 0, sizeof(uint32_t), out)) return 0;
    uint32_t n;
    std::memcpy(&n, out.data(), sizeof(n));
    return n;
}

} // namespace

TEST_CASE("scene: prewarming never allocates a description's persistent resources") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    const Hash128 h = counting(s);
    const Id id = s.square({112, 32, 0}, 8, kClear, 0, h);
    s.w->step();
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d, s.lib.order());
    for (int i = 0; i < 180; ++i) {
        s.w->step();
        r.render(unit_view(), target, kSize, kSize);
    }
    CHECK(r.persistent(id, h, "counter") == kNoHandle);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: panning does not run the near look on every frame") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d, s.lib.order());
    r.render(unit_view(), target, kSize, kSize);
    s.square({112, 32, 0}, 8, kBlue);
    s.w->step();
    for (int i = 0; i < 28; ++i) {
        ViewParams view = unit_view();
        view.camera.x += i + 1;
        r.render(view, target, kSize, kSize);
    }
    CHECK(r.stats().descriptions == 0);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: a time-limited near look eventually reaches every waiting description") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    std::vector<Hash128> hashes;
    for (int i = 0; i < 30; ++i) {
        const Hash128 h{uint64_t(i + 10), 55};
        hashes.push_back(h);
        s.square({100, 32, 0}, 8, kBlue, 0, h);
    }
    s.w->step();
    std::vector<Hash128> asked;
    s.w->payloads().on_miss = [&](Hash128 h, bool) {
        if (std::find(hashes.begin(), hashes.end(), h) == hashes.end()) return;
        asked.push_back(h);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d, s.lib.order());
    for (int i = 0; i < 1200; ++i) {
        RenderOptions options;
        options.shown_at = double(i + 1) / 120;
        r.render(unit_view(), target, kSize, kSize, options);
    }
    for (Hash128 h : hashes) CHECK(std::find(asked.begin(), asked.end(), h) != asked.end());
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: transients and cached descriptions unused for a while are freed, so a changing target size does not grow the pool") {
    Device* d = scene_device();
    if (!d) return;
    constexpr uint32_t kHalf = kSize / 2;
    Scene s;
    Resource scratch;
    scratch.name = "scratch";
    scratch.kind = Kind::Texture;
    Id id = s.square({8, 8, 0}, 4, kBlue, 0, put(*s.w, with_scratch(s, scratch)));
    s.w->step();
    DeviceHandle full = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    DeviceHandle half = d->create_texture({kHalf, kHalf, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d, s.lib.order());
    for (int i = 0; i < 3; ++i) render_whole(*s.w, r, unit_view(), full, kSize, kSize);
    CHECK(r.stats().pooled == 1);
    for (uint64_t i = 0; i <= kKeepRenderings + 1; ++i) r.render(unit_view(), half, kHalf, kHalf);
    CHECK(r.stats().pooled == 1);
    s.w->destroy(id);
    s.w->step();
    for (uint64_t i = 0; i <= kKeepRenderings + 1; ++i) r.render(unit_view(), half, kHalf, kHalf);
    RenderStats after = r.stats();
    CHECK(after.pooled == 0);
    CHECK(after.descriptions == 0);
    CHECK(after.shaders == 0);
    d->destroy(full);
    d->destroy(half);
    check_clean();
}

TEST_CASE("scene: persistent state lives as long as its element carries the description, however long it is off screen") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    Hash128 h = counting(s);
    Id id = s.square({16, 16, 0}, 8, kClear, 0, h);
    s.w->step();
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d, s.lib.order());
    ViewParams away = unit_view();
    away.camera = {1e6, 1e6, 0};
    for (int i = 0; i < 2; ++i) render_whole(*s.w, r, unit_view(), target, kSize, kSize);
    for (uint64_t i = 0; i <= kKeepRenderings + 1; ++i) r.render(away, target, kSize, kSize);
    r.render(unit_view(), target, kSize, kSize);
    CHECK(counted(*d, r, id, h) == 3 * kSize);
    s.w->destroy(id);
    s.w->step();
    r.render(unit_view(), target, kSize, kSize);
    CHECK(r.stats().persistent == 0);
    d->destroy(target);
    check_clean();
}

namespace {

constexpr float kGlyphSize = 40;
// How far the scene's glyph coverage may be from hb-raster's at one pixel, and on average over the pixels either covers.
constexpr float kCoverageTolerance = 0.25f, kMeanCoverageTolerance = 0.03f;
constexpr int kMinGlyphPixels = 100;
// Board units between pen samples, and milliseconds.
constexpr float kInkStep = 1, kSampleMs = 8;
constexpr int kFarStrokes = 200;
constexpr uint32_t kImageSide = 16;
constexpr double kFarX = 1000;

std::vector<char> inter_font() {
    std::ifstream f(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// Pen samples every kInkStep along the lines between the corners.
std::vector<ink::Sample> pen_path(std::initializer_list<Vec2> corners) {
    std::vector<ink::Sample> out;
    auto add = [&](float x, float y) {
        ink::Sample p;
        p.x = x;
        p.y = y;
        p.t = float(out.size()) * kSampleMs;
        out.push_back(p);
    };
    const Vec2* last = nullptr;
    for (const Vec2& c : corners) {
        if (!last) add(c.x, c.y);
        else {
            float dx = c.x - last->x, dy = c.y - last->y;
            int steps = std::max(1, int(std::ceil(std::sqrt(dx * dx + dy * dy) / kInkStep)));
            for (int i = 1; i <= steps; ++i) add(last->x + dx * float(i) / float(steps), last->y + dy * float(i) / float(steps));
        }
        last = &c;
    }
    return out;
}

// An even-width brush that follows the pen exactly.
ink::Brush even_brush(float size, Vec4 srgb) {
    ink::Brush b;
    b.size = size;
    b.thinning = 0;
    b.streamline = 0;
    b.color = srgb;
    return b;
}

Id stroke(Scene& s, std::initializer_list<Vec2> corners, float size, Vec4 srgb, Vec3d at = {}) {
    Placement p;
    p.pos = at;
    return ink::create(*s.w, pen_path(corners), even_brush(size, srgb), {}, p, s.lib.root());
}

// hb-raster's coverage of the text's glyphs on the unit view, one value per pixel, rows from the top.
std::vector<float> rasterised(World& w, Id id, const std::vector<char>& font) {
    std::vector<float> out(size_t(kSize) * kSize, 0);
    text::GlyphRuns g = text::glyph_runs(w, id);
    const WorldPlacement* at = w.get<WorldPlacement>(id);
    REQUIRE(at);
    hb_blob_t* blob = hb_blob_create(font.data(), unsigned(font.size()), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    hb_face_t* face = hb_face_create(blob, 0);
    hb_font_t* hb = hb_font_create(face);
    float upem = float(hb_face_get_upem(face));
    hb_raster_draw_t* draw = hb_raster_draw_create_or_fail();
    REQUIRE(draw);
    // Raster space is the board with y up, so row r of the image is pixel row kSize - 1 - r.
    hb_raster_extents_t extents{0, -int(kSize), kSize, kSize, 0};
    for (const text::Run& run : g.runs)
        for (uint32_t i = run.first; i < run.first + run.count; ++i) {
            const text::Glyph& glyph = g.glyphs[i];
            float scale = run.size / upem;
            hb_raster_draw_set_transform(draw, scale, 0, 0, scale, float(at->pos.x) + glyph.x, -(float(at->pos.y) + glyph.y));
            hb_raster_draw_set_extents(draw, &extents);
            hb_raster_draw_glyph(draw, hb, glyph.id);
            hb_raster_image_t* image = hb_raster_draw_render(draw);
            REQUIRE(image);
            hb_raster_extents_t got{};
            hb_raster_image_get_extents(image, &got);
            const uint8_t* alpha = hb_raster_image_get_buffer(image);
            for (uint32_t r = 0; r < kSize; ++r)
                for (uint32_t x = 0; x < kSize; ++x) {
                    float& px = out[size_t(kSize - 1 - r) * kSize + x];
                    px = std::min(1.0f, px + float(alpha[size_t(r) * got.stride + x]) / 255.0f);
                }
            hb_raster_draw_recycle_image(draw, image);
        }
    hb_raster_draw_destroy(draw);
    hb_font_destroy(hb);
    hb_face_destroy(face);
    hb_blob_destroy(blob);
    return out;
}

void check_drew(const RenderResult& res, uint32_t elements, uint32_t items) {
    for (const Refusal& r : res.refused) FAIL_CHECK("refused: " << r.reason);
    CHECK(res.drawn == elements);
    CHECK(res.scene_items == items);
}

} // namespace

TEST_CASE("scene: text glyphs cover what HarfBuzz's CPU rasteriser covers") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    std::vector<char> font = inter_font();
    REQUIRE(!font.empty());
    text::Style style;
    style.size = kGlyphSize;
    Placement at;
    at.pos = {8, 4, 0};
    Id id = text::create(*s.w, "S", text::add_font(*s.w, font.data(), font.size()), style, at, s.lib.root());
    s.w->step();
    RenderResult res;
    Image img = draw(s, *d, unit_view(), "scene-glyph", &res);
    check_drew(res, 0, 1);
    std::vector<float> want = rasterised(*s.w, id, font);
    float worst = 0, sum = 0;
    int covered = 0;
    for (uint32_t y = 0; y < kSize; ++y)
        for (uint32_t x = 0; x < kSize; ++x) {
            float got = img.at(x, y).w, ref = want[size_t(y) * kSize + x];
            if (got == 0 && ref == 0) continue;
            worst = std::max(worst, std::abs(got - ref));
            sum += std::abs(got - ref);
            ++covered;
        }
    float mean = sum / float(std::max(covered, 1));
    MESSAGE("glyph coverage against hb-raster over " << covered << " pixels: worst " << worst << ", mean " << mean);
    CHECK(covered > kMinGlyphPixels);
    CHECK(worst <= kCoverageTolerance);
    CHECK(mean <= kMeanCoverageTolerance);
    check_clean();
}

TEST_CASE("scene: a see-through stroke that crosses itself shows the overlap once, and its loop stays empty") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    stroke(s, {{8, 8}, {56, 56}, {56, 8}, {8, 56}}, 6, {0, 0, 1, 0.5f});
    s.w->step();
    RenderResult res;
    Image img = draw(s, *d, unit_view(), "scene-ink-overlap", &res);
    check_drew(res, 0, 1);
    Vec4 once = img.at(20, 20);
    CHECK(std::abs(once.w - 0.5f) < kHalfTolerance);
    check_pixel(img, 32, 32, once);
    check_pixel(img, 48, 32, kClear);
    check_pixel(img, 32, 52, kClear);
    check_clean();
}

TEST_CASE("scene: strokes draw in tree order around an element with a description of its own") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    stroke(s, {{8, 30}, {56, 30}}, 6, {1, 0, 0, 1});
    s.square({32, 32, 0}, 8, kBlue);
    stroke(s, {{34, 8}, {34, 56}}, 6, {0, 1, 0, 1});
    s.w->step();
    RenderResult res;
    Image img = draw(s, *d, unit_view(), "scene-order", &res);
    check_drew(res, 1, 2);
    check_pixel(img, 12, 30, working_colour({1, 0, 0, 1}));
    check_pixel(img, 28, 30, kBlue);
    check_pixel(img, 34, 34, working_colour({0, 1, 0, 1}));
    check_pixel(img, 34, 12, working_colour({0, 1, 0, 1}));
    check_clean();
}

TEST_CASE("scene: what another machine moves is drawn on its way, alike by a description of its own and by the GPU scene, and the scene says which step it shows") {
    Device* d = scene_device();
    if (!d) return;
    constexpr float kFrom = 10, kTo = 50;
    const Vec4 red = working_colour({1, 0, 0, 1});
    Scene s;
    s.use_gpu_scene();
    const Id square = s.square({kFrom, 16, 0}, 4, kBlue);
    const Id bar = stroke(s, {{0, -8}, {0, 8}}, 8, {1, 0, 0, 1}, {kFrom, 44, 0});
    Renderer r(*s.w, *d, s.lib.order());
    r.set_scene(put(*s.w, scene_description(s.scene_cull, s.scene_draw, r.scene().kinds())));
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    s.w->step();
    render_whole(*s.w, r, unit_view(), target, kSize, kSize);
    s.w->follow_registry(true);
    // A frame at this time, in steps of the main node, shows both at x; the step it shows.
    const auto shows = [&](double time, uint32_t x) {
        RenderOptions options;
        options.shown_at = time / 60;
        s.w->step();
        check_drew(r.render(unit_view(), target, kSize, kSize, options), 1, 1);
        const Image img = read_image(*d, target);
        for (uint32_t at = 2; at < kSize; at += 8) {
            check_pixel(img, at, 16, at == x ? kBlue : kClear);
            check_pixel(img, at, 44, at == x ? red : kClear);
        }
        return r.scene().shown_step();
    };
    s.w->set_board_step(1);
    CHECK(shows(6000, 10) == 1);
    const Author own = s.w->author(), main_node{kNodeDevice, sync::kSyncAgent};
    s.w->set_author(main_node);
    for (Id id : {square, bar}) {
        Placement p = *s.w->get<Placement>(id);
        p.pos.x = kTo;
        s.w->set(id, p);
    }
    s.w->collect(main_node);
    s.w->set_author(own);
    s.w->set_board_step(2);
    shows(6001.1, 26);
    CHECK(shows(6001.6, 34) == 1);
    CHECK(shows(6002.7, 50) == 2);
    d->destroy(target);
    check_clean();
}

namespace {

// How long the slow device compiles, and the longest a frame may take beside that.
constexpr std::chrono::milliseconds kCompiling{200};
constexpr double kLongFrame = 100;
// How often a case is run at most, while one of its frames is over that.
constexpr int kRounds = 3;
// How many frames are drawn while it is held at a compile, and how long any wait may take before the test gives up.
constexpr int kFramesBeside = 20;
constexpr std::chrono::seconds kEnough{20};

// One Renderer over a scene that changes; each picture goes to the exchange under a name.
class Watched {
public:
    Watched(Scene& s, Device& d) : s_(s), d_(d), target_(d.create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled})), r_(*s.w, d, s.lib.order()) {
        if (s.scene_draw) r_.set_scene(put(*s.w, scene_description(s.scene_cull, s.scene_draw, r_.scene().kinds())));
    }
    ~Watched() { d_.destroy(target_); }
    Image look(const std::string& name) {
        s_.w->step();
        result = render_whole(*s_.w, r_, unit_view(), target_, kSize, kSize);
        const Image img = read_image(d_, target_);
        gpu::exchange_image(name, img.rgba, img.width);
        return img;
    }
    // One step and the frame after it, with what is there by then.
    Image frame(ViewParams view = unit_view()) {
        bool sent = false;
        longest.of([&] {
            s_.w->step();
            sent = gpu::draw_and_go_on([&] { result = r_.render(view, target_, kSize, kSize); });
        });
        CHECK(sent);
        return read_image(d_, target_);
    }
    // Frames while the device is held at a compile, each with this look, and then it is let go: one that waited for it would never have ended.
    void frames_beside_compiling(gputest::FaultyDevice& slow, uint32_t x, uint32_t y, Vec4 look) {
        const auto enough = std::chrono::steady_clock::now() + kEnough;
        for (int beside = 0; beside < kFramesBeside; beside += slow.compiles_held > 0) {
            const Image img = frame();
            if (slow.held_too_long) break;
            check_pixel(img, x, y, look);
            REQUIRE(std::chrono::steady_clock::now() < enough);
        }
        slow.let_go();
        CHECK_MESSAGE(!slow.held_too_long, "a frame waited for a shader to compile");
    }
    // Frames until the pixel is `last`, and `until_then` in each one before.
    void frames_until(uint32_t x, uint32_t y, Vec4 until_then, Vec4 last) {
        const auto enough = std::chrono::steady_clock::now() + kEnough;
        for (Image img = frame(); !same_pixel(img, x, y, last); img = frame()) {
            check_pixel(img, x, y, until_then);
            REQUIRE(std::chrono::steady_clock::now() < enough);
        }
    }
    // A version of the scene that draws over this colour.
    void use_scene(Hash128 draw, Vec4 ground) {
        Description next = scene_description(s_.scene_cull, draw, r_.scene().kinds());
        next.passes.back().color[0] = {0, Load::Clear, ground};
        r_.set_scene(put(*s_.w, next));
    }
    RenderResult result;
    // Of whole frames, the driver's part too.
    Longest longest;

private:
    Scene& s_;
    Device& d_;
    DeviceHandle target_;
    Renderer r_;
};

// Runs a case that returns its longest frame, again if that was over the limit: a compile holds a frame up every time, a paused machine doesn't.
void check_no_long_frame(const std::function<double(Device&)>& run) {
    Device* d = scene_device();
    if (!d) return;
    double longest = kLongFrame;
    for (int round = 1; round <= kRounds && longest >= kLongFrame; ++round) {
        longest = run(*d);
        if (!gpu::frames_are_timed()) {
            MESSAGE("no frame is timed: Metal's checking layer is on");
            return;
        }
        MESSAGE("round " << round << ": the longest frame took " << longest << " ms");
    }
    CHECK(longest < kLongFrame);
}

// A colour that a description brings itself.
Resource own_colour(Vec4 rgba) {
    Resource r;
    r.name = "color";
    r.origin = Origin::Constant;
    r.data.resize(sizeof(rgba));
    std::memcpy(r.data.data(), &rgba, sizeof(rgba));
    return r;
}

// A description's or a shader's bytes, which come to the scene later than their hash.
struct ToCome {
    std::vector<std::byte> bytes;
    Hash128 hash = content_hash(bytes.data(), bytes.size());
    void arrive(World& w) const { w.payloads().put(bytes.data(), bytes.size(), w.step_number()); }
};

} // namespace

TEST_CASE("scene: an entity whose shader has a new version keeps its old look until all of it is here") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    const Id id = s.square({16, 16, 0}, 8, kBlue);
    std::optional<Shader> shader = get_shader(*s.w, s.shader);
    REQUIRE(shader);
    shader->compilers = "a new version";
    const ToCome record{encode(*shader)};
    const Vec4 green{0, 1, 0, 1};
    const ToCome description{encode(fill(record.hash, own_colour(green)))};

    Watched watched(s, *d);
    check_pixel(watched.look("version-old"), 16, 16, kBlue);
    s.w->set(id, RenderDescription{description.hash});
    check_pixel(watched.look("version-named"), 16, 16, kBlue);
    description.arrive(*s.w);
    check_pixel(watched.look("version-described"), 16, 16, kBlue);
    CHECK(watched.result.refused.empty());
    CHECK_FALSE(s.w->has<RenderFailure>(id));
    record.arrive(*s.w);
    check_pixel(watched.look("version-new"), 16, 16, green);
    check_clean();
}

TEST_CASE("scene: a pipeline the device can't make is asked for once, and its entity is refused for the same reason in every frame") {
    Device* d = scene_device();
    if (!d) return;
    gputest::FaultyDevice faulty(*d);
    faulty.refuse_pipelines = "its code doesn't compile here";
    Scene s;
    const Id id = s.square({16, 16, 0}, 8, kBlue);
    Renderer r(*s.w, faulty, s.lib.order());
    const DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    for (int frame = 0; frame < 3; ++frame) {
        s.w->step();
        const RenderResult result = render_whole(*s.w, r, unit_view(), target, kSize, kSize);
        REQUIRE(result.refused.size() == 1);
        CHECK(result.refused[0].element == id);
        CHECK(result.refused[0].reason == "pipeline: its code doesn't compile here");
    }
    CHECK(faulty.pipelines_asked == 1);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: a new shader is compiled beside the frames, and its entity keeps its look until then" * doctest::test_suite("frame time")) {
    check_no_long_frame([](Device& d) {
        gputest::FaultyDevice slow(d);
        const Vec4 green{0, 1, 0, 1};
        Scene s;
        const Id id = s.square({16, 16, 0}, 8, kBlue);
        Watched watched(s, slow);
        check_pixel(watched.look("beside-old"), 16, 16, kBlue);
        slow.hold_compiling();
        s.w->set(id, RenderDescription{put(*s.w, fill(s.shader, own_colour(green), Cull::Front))});
        watched.frames_beside_compiling(slow, 16, 16, kBlue);
        watched.frames_until(16, 16, kBlue, green);
        CHECK(slow.pipelines_asked == 2);
        CHECK_FALSE(s.w->has<RenderFailure>(id));
        check_clean();
        return watched.longest.ms;
    });
}

TEST_CASE("scene: an entity whose first shader is still being compiled shows its plain look, then its own, and that at once when it comes back into view" * doctest::test_suite("frame time")) {
    check_no_long_frame([](Device& d) {
        gputest::FaultyDevice slow(d);
        Scene s;
        s.use_gpu_scene();
        const Id line = stroke(s, {{8, 30}, {56, 30}}, 6, {1, 0, 0, 1});
        s.w->set(line, gputest::Tint{kBlue});
        const Vec4 plain = working_colour({1, 0, 0, 1});
        Watched watched(s, slow);
        check_pixel(watched.look("beside-plain"), 32, 30, plain);
        slow.hold_compiling();
        s.w->set(line, RenderDescription{s.tinted});
        watched.frames_beside_compiling(slow, 32, 30, plain);
        watched.frames_until(32, 30, plain, kBlue);

        const int asked = slow.pipelines_asked;
        ViewParams away = unit_view();
        away.camera = {1e6, 1e6, 0};
        for (uint64_t i = 0; i <= kKeepRenderings + 1; ++i) watched.frame(away);
        check_pixel(watched.frame(), 32, 30, kBlue);
        CHECK(slow.pipelines_asked == asked);
        check_clean();
        return watched.longest.ms;
    });
}

TEST_CASE("scene: a shader that takes long and doesn't compile is told once, asked for once, and leaves the entity its plain look" * doctest::test_suite("frame time")) {
    check_no_long_frame([](Device& d) {
        gputest::FaultyDevice slow(d);
        Scene s;
        s.use_gpu_scene();
        const Id line = stroke(s, {{8, 30}, {56, 30}}, 6, {1, 0, 0, 1});
        const Vec4 plain = working_colour({1, 0, 0, 1});
        Watched watched(s, slow);
        check_pixel(watched.look("beside-plain"), 32, 30, plain);
        const int asked = slow.pipelines_asked;
        slow.hold_compiling();
        slow.refuse_pipelines = "its code doesn't compile here";
        s.w->set(line, gputest::Tint{kBlue});
        s.w->set(line, RenderDescription{s.tinted});
        watched.frames_beside_compiling(slow, 32, 30, plain);
        CHECK_FALSE(s.w->has<RenderFailure>(line));
        int told = 0;
        for (int frame = 0; frame < 2 * int(kKeepRenderings) || !nothing_loads(*s.w); ++frame) {
            check_pixel(watched.frame(), 32, 30, plain);
            for (const Change& c : s.w->step_changes()) told += c.type == s.w->type<RenderFailure>();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(told == 1);
        REQUIRE(s.w->has<RenderFailure>(line));
        CHECK(std::string(s.w->get<RenderFailure>(line)->why) == "pipeline: its code doesn't compile here");
        ViewParams away = unit_view();
        away.camera = {1e6, 1e6, 0};
        for (uint64_t i = 0; i <= kKeepRenderings + 1; ++i) watched.frame(away);
        check_pixel(watched.frame(), 32, 30, plain);
        load_all(*s.w);
        CHECK(slow.pipelines_asked == asked + 1);
        check_clean();
        return watched.longest.ms;
    });
}

TEST_CASE("scene: its own shaders are compiled beside the frames before there is anything to draw, and a new version takes over once it is compiled" * doctest::test_suite("frame time")) {
    check_no_long_frame([](Device& d) {
        gputest::FaultyDevice slow(d);
        Scene s;
        s.use_gpu_scene();
        Watched watched(s, slow);
        watched.frame();
        load_all(*s.w);
        for (uint64_t i = 0; i <= kKeepRenderings + 1; ++i) watched.frame();
        const int asked = slow.pipelines_asked;
        stroke(s, {{8, 30}, {56, 30}}, 6, {1, 0, 0, 1});
        const Vec4 red = working_colour({1, 0, 0, 1});
        check_pixel(watched.frame(), 32, 30, red);
        CHECK(slow.pipelines_asked == asked);

        slow.hold_compiling();
        watched.use_scene(gpu::shader(*s.w, "scene_whole"), kBlue);
        watched.frames_beside_compiling(slow, 32, 10, kClear);
        watched.frames_until(32, 10, kClear, kBlue);
        check_pixel(watched.frame(), 32, 30, red);
        check_clean();
        return watched.longest.ms;
    });
}

TEST_CASE("scene: a new version of its shaders that the device can't compile is told, and the one before goes on") {
    Device* d = scene_device();
    if (!d) return;
    gputest::FaultyDevice faulty(*d);
    Scene s;
    s.use_gpu_scene();
    stroke(s, {{8, 30}, {56, 30}}, 6, {1, 0, 0, 1});
    const Vec4 red = working_colour({1, 0, 0, 1});
    Watched watched(s, faulty);
    check_pixel(watched.look("scene-version-before"), 32, 30, red);
    faulty.refuse_pipelines = "its code doesn't compile here";
    watched.use_scene(gpu::shader(*s.w, "scene_whole"), kBlue);
    for (int frame = 0; frame < 3; ++frame) {
        const Image img = watched.look("scene-version-failed");
        check_pixel(img, 32, 30, red);
        check_pixel(img, 32, 10, kClear);
        REQUIRE(watched.result.refused.size() == 1);
        CHECK(watched.result.refused[0].element == Id{});
        CHECK(watched.result.refused[0].reason == "the GPU scene: pipeline: its code doesn't compile here");
        CHECK_FALSE(watched.result.refused[0].loading);
    }
    check_clean();
}

TEST_CASE("scene: an entity drawn alone isn't drawn until the code of its new description is here, and as before while only a payload is missing") {
    Device* d = scene_device();
    if (!d) return;
    gputest::FaultyDevice slow(*d);
    Scene s;
    RenderOptions alone;
    alone.only = s.square({16, 16, 0}, 8, kBlue);
    Renderer r(*s.w, slow, s.lib.order());
    const DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    const auto frame = [&] {
        s.w->step();
        return r.render(unit_view(), target, kSize, kSize, alone);
    };
    s.w->step();
    render_whole(*s.w, r, unit_view(), target, kSize, kSize, alone);
    check_pixel(read_image(*d, target), 16, 16, kBlue);

    const Vec4 green{0, 1, 0, 1};
    const ToCome colour{{std::as_bytes(std::span(&green, 1)).begin(), std::as_bytes(std::span(&green, 1)).end()}};
    Resource from_payload = world_resource("color", Kind::Buffer, Source::Payload, "gputest::Palette");
    from_payload.world.field = "colors";
    from_payload.world.view = "bytes";
    slow.compiling_takes = kCompiling;
    s.w->set(alone.only, gputest::Palette{colour.hash});
    s.w->set(alone.only, RenderDescription{put(*s.w, fill(s.shader, from_payload, Cull::Front))});
    const RenderResult waits = frame();
    CHECK(waits.awaits_code);
    CHECK(waits.drawn == 0);
    CHECK(waits.refused.empty());
    load_all(*s.w);
    CHECK(slow.pipelines_asked == 2);
    const RenderResult goes_on = frame();
    CHECK_FALSE(goes_on.awaits_code);
    CHECK(goes_on.drawn == 1);
    check_pixel(read_image(*d, target), 16, 16, kBlue);
    colour.arrive(*s.w);
    s.w->step();
    CHECK(render_whole(*s.w, r, unit_view(), target, kSize, kSize, alone).drawn == 1);
    check_pixel(read_image(*d, target), 16, 16, green);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: a renderer that goes has nothing more compiled than what is under way") {
    Device* d = scene_device();
    if (!d) return;
    gputest::FaultyDevice slow(*d);
    slow.compiling_takes = kCompiling;
    Scene s;
    int asked = 0;
    for (const Blend blend : {Blend::Over, Blend::Add, Blend::Replace})
        for (const Cull cull : {Cull::None, Cull::Back, Cull::Front}) {
            Description look = fill(s.shader, own_colour(kBlue), cull);
            look.pipelines[0].blend = blend;
            s.square({16, 16, 0}, 8, kBlue, 0, put(*s.w, look));
        }
    {
        Watched watched(s, slow);
        // What the first asks for is begun with the second.
        watched.frame();
        watched.frame();
        std::this_thread::sleep_for(kCompiling / 4);
        asked = slow.pipelines_asked;
        CHECK(asked > 0);
        CHECK(asked < 9);
    }
    CHECK(slow.pipelines_asked == asked);
    load_all(*s.w);
    CHECK(slow.pipelines_asked == asked);
    check_clean();
}

TEST_CASE("scene: a renderer that goes while its shaders are being compiled leaves nothing behind") {
    Device* d = scene_device();
    if (!d) return;
    gputest::FaultyDevice slow(*d);
    slow.compiling_takes = kCompiling / 4;
    Scene s;
    s.use_gpu_scene();
    s.square({16, 16, 0}, 8, kBlue);
    for (int i = 0; i < 2; ++i) {
        Watched watched(s, slow);
        watched.frame();
        watched.frame();
        std::this_thread::sleep_for(i * kCompiling / 8);
    }
    load_all(*s.w);
    check_clean();
}

TEST_CASE("scene: an entity this device can't draw by its description shows its plain look, and says why") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    const Id line = stroke(s, {{8, 30}, {56, 30}}, 6, {1, 0, 0, 1});
    const Vec4 plain = working_colour({1, 0, 0, 1});
    s.w->set(line, gputest::Tint{kBlue});
    const ToCome tinted{encode(fill(s.shader, world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint"), Cull::Back))};

    // Its first shader is still on its way, so nothing has failed.
    Watched watched(s, *d);
    s.w->set(line, RenderDescription{tinted.hash});
    check_pixel(watched.look("plain-to-come"), 32, 30, plain);
    CHECK_FALSE(s.w->has<RenderFailure>(line));

    Resource unknown = world_resource("color", Kind::Buffer, Source::Payload, "gputest::Palette");
    unknown.world.field = "colors";
    unknown.world.view = "dv.unknown";
    const Hash128 failing = put(*s.w, fill(s.shader, unknown));
    s.w->set(line, gputest::Palette{});
    s.w->set(line, RenderDescription{failing});
    check_pixel(watched.look("plain-failed"), 32, 30, plain);
    REQUIRE(watched.result.refused.size() == 1);
    const RenderFailure* told = s.w->get<RenderFailure>(line);
    REQUIRE(told);
    CHECK(told->description == failing.lo);
    CHECK(std::string(told->why) == "this device has no payload view dv.unknown");

    // Its author's next version works.
    s.w->set(line, RenderDescription{s.tinted});
    const Image fixed = watched.look("plain-fixed");
    check_drew(watched.result, 1, 0);
    check_pixel(fixed, 32, 30, kBlue);
    check_pixel(fixed, 7, 28, kBlue);
    check_clean();
}

TEST_CASE("scene: an entity with only a description shows the area over its box until it can be drawn, and nothing of it once it is") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    const Vec4 area = working_colour(kPlainLook);
    const ToCome tinted{encode(fill(s.shader, world_resource("color", Kind::Buffer, Source::Component, "gputest::Tint"), Cull::Back))};
    const Id id = s.square({32, 32, 0}, 8, kHalfRed, 0, tinted.hash);
    Watched watched(s, *d);
    const Image to_come = watched.look("area-to-come");
    check_pixel(to_come, 32, 32, area);
    check_pixel(to_come, 25, 39, area);
    check_pixel(to_come, 22, 32, kClear);
    CHECK_FALSE(s.w->has<RenderFailure>(id));

    s.w->set(id, Bounds{{-16, -16, 0}, {8, 8, 0}});
    check_pixel(watched.look("area-larger"), 18, 18, area);

    Resource unknown = world_resource("color", Kind::Buffer, Source::Payload, "gputest::Palette");
    unknown.world.field = "colors";
    unknown.world.view = "dv.unknown";
    s.w->set(id, gputest::Palette{});
    s.w->set(id, RenderDescription{put(*s.w, fill(s.shader, unknown))});
    check_pixel(watched.look("area-failed"), 32, 32, area);
    CHECK(s.w->has<RenderFailure>(id));

    // Each frame has one of the two: an area that stayed would lie over the look.
    s.w->set(id, RenderDescription{s.tinted});
    const auto enough = std::chrono::steady_clock::now() + kEnough;
    do {
        const Image img = watched.frame();
        CHECK(watched.result.drawn + watched.result.scene_items == 1);
        check_pixel(img, 32, 32, watched.result.drawn ? kHalfRed : area);
        REQUIRE(std::chrono::steady_clock::now() < enough);
    } while (!watched.result.drawn);
    check_pixel(watched.look("area-gone"), 32, 32, kHalfRed);
    check_clean();
}

namespace {

std::vector<unsigned char> white_png() {
    const std::vector<uint8_t> texels(size_t(kImageSide * kImageSide * 4), 255);
    int length = 0;
    unsigned char* png = stbi_write_png_to_mem(texels.data(), int(kImageSide) * 4, int(kImageSide), int(kImageSide), 4, &length);
    REQUIRE(png);
    const std::vector<unsigned char> out(png, png + length);
    STBIW_FREE(png);
    return out;
}

// One whose size can be read, and whose pixels can't.
Id torn_photo(Scene& s, Vec3d pos) {
    const std::vector<unsigned char> png = white_png();
    Placement at;
    at.pos = pos;
    const Id id = image::create(*s.w, png.data(), png.size() - 20, at, s.lib.root());
    REQUIRE(id);
    return id;
}

void give_good_file(World& w, Id id) {
    const std::vector<unsigned char> png = white_png();
    w.set(id, image::Image{w.payloads().put(png.data(), png.size(), w.step_number()), kImageSide, kImageSide, 4, 0});
}

} // namespace

TEST_CASE("scene: a photo whose pixels can't be read and a video that can't be played show the area over their boxes") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    const Id torn = torn_photo(s, {});
    Placement at;
    at.pos = {0, 32, 0};
    at.scale = {0.1f, 0.1f, 1};
    const Id video = video::create(*s.w, "no video", 8, at, s.lib.root());
    CHECK(s.w->has<RenderFailure>(video));
    Watched watched(s, *d);
    const Image img = watched.look("area-unreadable");
    check_pixel(img, 8, 8, working_colour(kPlainLook));
    check_pixel(img, 16, 40, working_colour(kPlainLook));
    check_pixel(img, 40, 8, kClear);
    check_pixel(img, 16, 56, kClear);
    REQUIRE(watched.result.refused.size() == 1);
    CHECK(watched.result.refused[0].element == torn);
    CHECK_FALSE(watched.result.refused[0].loading);

    const RenderFailure* told = s.w->get<RenderFailure>(torn);
    REQUIRE(told);
    CHECK(told->description == 0);
    CHECK(std::string(told->why) == std::string(model::kItsFile) + "can't be drawn here: " + watched.result.refused[0].reason);
    give_good_file(*s.w, torn);
    check_pixel(watched.look("area-read"), 8, 8, working_colour({1, 1, 1, 1}));
    CHECK_FALSE(s.w->has<RenderFailure>(torn));
    check_clean();
}

TEST_CASE("scene: what is said of a photo's file, or no longer is, leaves a reason of another kind as it was") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    const Id described = torn_photo(s, {}), unwired = torn_photo(s, {16, 0, 0}), video = video::create(*s.w, "no video", 8, {}, s.lib.root());
    const Hash128 unknown = s.w->payloads().put("no description", 14, s.w->step_number());
    s.w->set(described, RenderDescription{unknown});
    s.w->set(unwired, RenderFailure{0, "no wire brings its picture"});
    give_good_file(*s.w, video);
    const auto why = [&](Id id) {
        const RenderFailure* told = s.w->get<RenderFailure>(id);
        return told ? std::string(told->why) : std::string();
    };
    const std::string of_video = why(video);
    REQUIRE(of_video.starts_with(model::kItsFile));
    Watched watched(s, *d);
    watched.look("reasons-kept");
    REQUIRE(s.w->has<RenderFailure>(described));
    CHECK(s.w->get<RenderFailure>(described)->description == unknown.lo);
    CHECK(why(unwired) == "no wire brings its picture");
    CHECK(why(video) == of_video);
    give_good_file(*s.w, unwired);
    watched.look("reasons-kept-by-a-good-file");
    CHECK(why(unwired) == "no wire brings its picture");
    check_clean();
}

TEST_CASE("scene: an image draws in a segment of its own, over the strokes before it and under those after") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    // Quadrants of red, green, blue and white, one texel per pixel, so filtering never mixes texels on either backend.
    const uint8_t quadrants[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
    std::vector<uint8_t> texels;
    for (uint32_t y = 0; y < kImageSide; ++y)
        for (uint32_t x = 0; x < kImageSide; ++x) {
            const uint8_t* q = quadrants[(y >= kImageSide / 2 ? 2 : 0) + (x >= kImageSide / 2 ? 1 : 0)];
            texels.insert(texels.end(), q, q + 4);
        }
    int length = 0;
    unsigned char* png = stbi_write_png_to_mem(texels.data(), int(kImageSide) * 4, int(kImageSide), int(kImageSide), 4, &length);
    REQUIRE(png);
    Placement at;
    at.pos = {16, 16, 0};
    stroke(s, {{8, 18}, {56, 18}}, 4, {0, 0, 0, 1});
    image::create(*s.w, png, size_t(length), at, s.lib.root());
    STBIW_FREE(png);
    stroke(s, {{8, 24}, {56, 24}}, 4, {1, 1, 0, 1});
    s.w->step();
    RenderResult res;
    Image img = draw(s, *d, unit_view(), "scene-image-segment", &res);
    check_drew(res, 0, 3);
    check_picture_pixel(img, 17, 17, quadrants[0]);
    check_picture_pixel(img, 29, 17, quadrants[1]);
    check_picture_pixel(img, 29, 29, quadrants[3]);
    check_pixel(img, 40, 18, working_colour({0, 0, 0, 1}));
    check_pixel(img, 24, 24, working_colour({1, 1, 0, 1}));
    check_clean();
}

TEST_CASE("scene: a picture that is shown small has in each pixel the mean light of those it stands for") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    // One white column in four, of which a single sample in the middle sees nothing.
    constexpr int kSide = 64;
    std::vector<uint8_t> texels;
    for (int i = 0; i < kSide * kSide; ++i) {
        const uint8_t light = i % 4 ? 0 : 255;
        texels.insert(texels.end(), {light, light, light, 255});
    }
    int length = 0;
    unsigned char* png = stbi_write_png_to_mem(texels.data(), kSide * 4, kSide, kSide, 4, &length);
    REQUIRE(png);
    Placement at;
    at.pos = {16, 16, 0};
    at.scale = {0.25f, 0.25f, 1};
    image::create(*s.w, png, size_t(length), at, s.lib.root());
    STBIW_FREE(png);
    s.w->step();
    RenderResult res;
    const Image img = draw(s, *d, unit_view(), "scene-image-small", &res);
    check_drew(res, 0, 1);
    for (const uint32_t x : {17u, 22u, 30u}) check_pixel(img, x, 24, {0.25f, 0.25f, 0.25f, 1});
    check_clean();
}

TEST_CASE("scene: the lasso's loop is a thin dashed line and a selection has a thin frame, over everything, equally thick at any zoom, and only on the iPad whose they are") {
    Device* d = scene_device();
    if (!d) return;
    const Vec4 red{1, 0, 0, 1};
    for (const float zoom : {1.f, 2.f}) {
        CAPTURE(zoom);
        Scene s;
        s.use_gpu_scene();
        s.w->system("dv.selection", [](World&) {});
        const Id view = s.w->create(s.lib.root());
        s.w->set(view, ViewState{});
        // On the screen the line runs along y = 10 from x = 4, and the square is 8 wide around (32, 40).
        input::LassoLoop loop;
        loop.count = 2;
        loop.points[0] = {4 / zoom, 10 / zoom};
        loop.points[1] = {60 / zoom, 10 / zoom};
        s.w->set(view, loop);
        s.square({16 / zoom, 10 / zoom, 0}, 3 / zoom, red);
        const Id square = s.square({32 / zoom, 40 / zoom, 0}, 4 / zoom, red);
        s.w->set(square, input::Selected{view});
        s.w->step();
        const ViewParams look{{kSize / 2.0 / zoom, kSize / 2.0 / zoom, 0}, zoom, {float(kSize), float(kSize)}, 1};
        const std::string name = "lasso-zoom-" + std::to_string(int(zoom));
        const Image img = draw(s, *d, look, name);
        const auto painted = [&](uint32_t x, uint32_t y) { return img.at(x, y).z > 0.5f; };
        // Six points drawn, four left out.
        for (const uint32_t x : {6u, 7u, 17u, 26u, 27u}) CHECK_MESSAGE(painted(x, 9), x);
        for (const uint32_t x : {2u, 11u, 12u, 21u, 22u, 62u}) CHECK_MESSAGE(!painted(x, 9), x);
        for (const uint32_t y : {7u, 12u}) CHECK_MESSAGE(!painted(7, y), y);
        // Its own size and the margin: from 16 to 48 across, and from 24 to 56 down.
        const std::pair<uint32_t, uint32_t> on_frame[] = {{32, 24}, {32, 55}, {16, 40}, {47, 40}}, beside_it[] = {{32, 21}, {32, 27}, {12, 40}, {20, 40}, {32, 60}};
        for (const auto& p : on_frame) CHECK_MESSAGE(painted(p.first, p.second), p.first << "," << p.second);
        for (const auto& p : beside_it) check_pixel(img, p.first, p.second, kClear);
        check_pixel(img, 32, 40, red);
    }
    // Another iPad's view and selection, as the main node holds them.
    Scene s;
    s.use_gpu_scene();
    s.w->system("dv.selection", [](World&) {});
    const Id machine(7, 1), view(7, 2), square(7, 3);
    REQUIRE(s.w->create_with_id(machine));
    s.w->set(machine, MachineKey{});
    REQUIRE(s.w->create_with_id(view, machine));
    s.w->set(view, ViewState{});
    REQUIRE(s.w->create_with_id(square, machine));
    s.w->set(square, Placement{{32, 32, 0}});
    s.w->set(square, Bounds{{-4, -4, 0}, {4, 4, 0}});
    s.w->set(square, input::Selected{view});
    s.w->step();
    RenderResult res;
    draw(s, *d, unit_view(), "lasso-elsewhere", &res);
    check_drew(res, 0, 0);
    check_clean();
}

TEST_CASE("scene: the lasso's loop and frame are drawn as its tool says") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    s.w->system("dv.selection", [](World&) {});
    const Id view = s.w->create(s.lib.root()), tool = s.w->create(view);
    s.w->set(view, ViewState{});
    input::Lasso look;
    look.color = {0, 1, 0, 1};
    look.thickness = 4;
    look.dash = 12;
    look.gap = 8;
    look.margin = 6;
    s.w->set(tool, look);
    input::LassoLoop loop;
    loop.count = 2;
    loop.points[0] = {4, 10};
    loop.points[1] = {60, 10};
    s.w->set(view, loop);
    s.w->set(s.square({32, 40, 0}, 4, {1, 0, 0, 1}), input::Selected{view});
    s.w->step();
    const Image img = draw(s, *d, unit_view(), "lasso-look");
    const Vec4 green = working_colour(look.color);
    // Twelve points drawn and eight left out, four thick around y = 10.
    for (const uint32_t x : {6u, 14u, 26u, 34u, 46u}) check_pixel(img, x, 10, green);
    for (const uint32_t x : {18u, 22u, 38u, 42u}) check_pixel(img, x, 10, kClear);
    for (const uint32_t y : {9u, 10u}) check_pixel(img, 8, y, green);
    for (const uint32_t y : {6u, 13u}) check_pixel(img, 8, y, kClear);
    // Its own size and the margin: from 22 to 42 across, and from 30 to 50 down.
    const std::pair<uint32_t, uint32_t> on_frame[] = {{32, 29}, {32, 50}, {21, 40}, {42, 40}}, beside_it[] = {{32, 26}, {32, 33}, {18, 40}, {25, 40}, {32, 53}};
    for (const auto& p : on_frame) check_pixel(img, p.first, p.second, green);
    for (const auto& p : beside_it) check_pixel(img, p.first, p.second, kClear);
    check_clean();
}

TEST_CASE("scene: items off screen are culled across many workgroups, and those on screen keep draw order") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    auto far_strokes = [&] {
        for (int i = 0; i < kFarStrokes; ++i) stroke(s, {{0, 0}, {10, 0}}, 2, {0, 0, 0, 1}, {kFarX, double(i), 0});
    };
    far_strokes();
    stroke(s, {{8, 30}, {56, 30}}, 6, {1, 0, 0, 1});
    far_strokes();
    stroke(s, {{34, 8}, {34, 56}}, 6, {0, 1, 0, 1});
    far_strokes();
    s.w->step();
    RenderResult res;
    Image img = draw(s, *d, unit_view(), "scene-culled", &res);
    check_drew(res, 0, 3 * kFarStrokes + 2);
    check_pixel(img, 12, 30, working_colour({1, 0, 0, 1}));
    check_pixel(img, 34, 30, working_colour({0, 1, 0, 1}));
    check_pixel(img, 34, 12, working_colour({0, 1, 0, 1}));
    check_pixel(img, 50, 50, kClear);
    check_clean();
}

namespace {

// A tilt that makes an element's bands slant across the pixel grid.
constexpr float kTiltRadians = 0.5f;
constexpr float kSmallGlyph = 9, kSeeThrough = 0.6f;
// Views in which the cover's bands and cells are many pixels, about one, and too thin to use.
constexpr float kNearZoom = 3, kFarZoom = 0.4f;

Id tilted_stroke(Scene& s, std::initializer_list<Vec2> corners, float size, Vec4 srgb, Vec3d at) {
    Placement p;
    p.pos = at;
    p.rot = Quat{0, 0, std::sin(kTiltRadians / 2), std::cos(kTiltRadians / 2)};
    return ink::create(*s.w, pen_path(corners), even_brush(size, srgb), {}, p, s.lib.root());
}

// Content the cover must keep exact: self-crossing see-through strokes, a tilted stroke, large and small text.
void cover_strokes(Scene& s) {
    stroke(s, {{6, 10}, {56, 40}, {10, 54}, {40, 6}}, 4, {0.2f, 0.4f, 0.9f, kSeeThrough});
    stroke(s, {{4, 60}, {60, 4}}, 2, {1, 0, 0, kSeeThrough});
}

void cover_tilted(Scene& s) { tilted_stroke(s, {{-20, 0}, {20, 0}, {0, 15}}, 3, {0, 0.6f, 0.2f, kSeeThrough}, {32, 40, 0}); }

void cover_text(Scene& s, const char* words, float size, Vec3d at) {
    std::vector<char> font = inter_font();
    REQUIRE(!font.empty());
    text::Style style;
    style.size = size;
    Placement p;
    p.pos = at;
    text::create(*s.w, words, text::add_font(*s.w, font.data(), font.size()), style, p, s.lib.root());
}

void cover_large_text(Scene& s) { cover_text(s, "Ag", kGlyphSize, {4, 8, 0}); }
void cover_small_text(Scene& s) { cover_text(s, "draw", kSmallGlyph, {36, 50, 0}); }

struct CoverContent {
    const char* name;
    void (*make)(Scene&);
};

constexpr CoverContent kCoverContents[] = {
    {"strokes", cover_strokes}, {"tilted", cover_tilted}, {"large-text", cover_large_text}, {"small-text", cover_small_text}};

// The shader invocations one rendering of the scene runs, where the backend counts them.
std::optional<gpu::Invocations> invocations_drawing(Scene& s, Device& d, const ViewParams& view) {
    DeviceHandle target = d.create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    Renderer r(*s.w, d, s.lib.order());
    r.set_scene(put(*s.w, scene_description(s.scene_cull, s.scene_draw, r.scene().kinds())));
    render_whole(*s.w, r, view, target, kSize, kSize);
    gpu::time_steps(true);
    r.render(view, target, kSize, kSize);
    std::optional<gpu::Invocations> n = gpu::invocations();
    gpu::time_steps(false);
    d.destroy(target);
    return n;
}

int covered(const Image& img) {
    int n = 0;
    for (size_t i = 3; i < img.rgba.size(); i += 4) n += img.rgba[i] > 0;
    return n;
}

void check_same(const Image& got, const Image& want, const std::string& what) {
    INFO(what);
    REQUIRE(got.rgba.size() == want.rgba.size());
    int differ = 0;
    float worst = 0;
    size_t first = 0;
    for (size_t i = 0; i < got.rgba.size(); ++i)
        if (got.rgba[i] != want.rgba[i]) {
            if (!differ) first = i / 4;
            ++differ;
            worst = std::max(worst, std::abs(got.rgba[i] - want.rgba[i]));
        }
    if (differ) {
        uint32_t x = uint32_t(first % kSize), y = uint32_t(first / kSize);
        Vec4 g = got.at(x, y), w = want.at(x, y);
        MESSAGE(what << ": " << differ << " values differ, by up to " << worst << "; the first at pixel " << x << "," << y << " is " << g.x << " "
                     << g.y << " " << g.z << " " << g.w << " against " << w.x << " " << w.y << " " << w.z << " " << w.w);
    }
    CHECK(differ == 0);
}

void check_close(const Image& got, const Image& want, const std::string& what) {
    INFO(what);
    REQUIRE(got.rgba.size() == want.rgba.size());
    size_t different = 0;
    float worst = 0;
    for (size_t i = 0; i < got.rgba.size(); ++i) {
        float delta = std::abs(got.rgba[i] - want.rgba[i]);
        if (!std::isfinite(delta) || delta > kHalfTolerance) ++different;
        if (std::isfinite(delta)) worst = std::max(worst, delta);
    }
    INFO(different << " values differ beyond tolerance; worst difference " << worst);
    CHECK(different == 0);
}

} // namespace

TEST_CASE("scene: an image that changes shows its old picture until the new one is decoded") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    const auto encoded = [&](std::array<uint8_t, 4> colour) {
        std::vector<uint8_t> texels;
        for (uint32_t i = 0; i < kImageSide * kImageSide; ++i) texels.insert(texels.end(), colour.begin(), colour.end());
        int length = 0;
        unsigned char* png = stbi_write_png_to_mem(texels.data(), int(kImageSide) * 4, int(kImageSide), int(kImageSide), 4, &length);
        REQUIRE(png);
        std::vector<unsigned char> out(png, png + length);
        STBIW_FREE(png);
        return out;
    };
    const std::vector<unsigned char> red = encoded({255, 0, 0, 255}), blue = encoded({0, 0, 255, 255});
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    Renderer r(*s.w, *d, s.lib.order());
    r.set_scene(put(*s.w, scene_description(s.scene_cull, s.scene_draw, r.scene().kinds())));
    render_whole(*s.w, r, unit_view(), target, kSize, kSize);
    const Id shown = image::create(*s.w, red.data(), red.size(), Placement{}, s.lib.root());
    s.w->step();
    const auto drawn = [&](const std::string& name) {
        CHECK(r.render(unit_view(), target, kSize, kSize).refused.empty());
        const Image img = read_image(*d, target);
        gpu::exchange_image(name, img.rgba, img.width);
        return img;
    };
    const Image to_come = drawn("scene-image-to-come");
    check_pixel(to_come, 8, 8, working_colour(kPlainLook));
    check_pixel(to_come, 8, kImageSide + 2, kClear);
    load_all(*s.w);
    check_pixel(drawn("scene-image-here"), 8, 8, working_colour({1, 0, 0, 1}));
    s.w->set(shown, image::Image{s.w->payloads().put(blue.data(), blue.size(), s.w->step_number()), kImageSide, kImageSide, 4, 0});
    s.w->step();
    check_pixel(drawn("scene-image-changing"), 8, 8, working_colour({1, 0, 0, 1}));
    load_all(*s.w);
    const uint8_t pure_blue[4] = {0, 0, 255, 255};
    check_picture_pixel(drawn("scene-image-changed"), 8, 8, pure_blue);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: what a description shows and is still being decoded is no failure, and one that can't be decoded is") {
    Device* d = scene_device();
    if (!d) return;
    std::atomic<bool> go_on{false};
    Scene s;
    Resource colour = world_resource("color", Kind::Buffer, Source::Payload, "gputest::Palette");
    colour.world.field = "colors";
    colour.world.view = "test.slow";
    const Id id = s.square({16, 16, 0}, 8, kBlue);
    s.w->set(id, RenderDescription{put(*s.w, fill(s.shader, colour))});
    s.w->set(id, gputest::Palette{s.w->payloads().put(&kBlue, sizeof(kBlue), s.w->step_number())});
    s.w->step();
    const DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    Renderer r(*s.w, *d, s.lib.order());
    r.views().add("test.slow", [&](std::span<const std::byte>, GpuData&, std::string& error) {
        for (int waited = 0; !go_on && waited < 10'000; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        error = "nothing can be made of it";
        return false;
    });
    const RenderResult waits = r.render(unit_view(), target, kSize, kSize);
    REQUIRE(waits.refused.size() == 1);
    CHECK(waits.refused[0].loading);
    CHECK(waits.to_come);
    CHECK_FALSE(s.w->has<RenderFailure>(id));

    go_on = true;
    load_all(*s.w);
    CHECK_FALSE(r.render(unit_view(), target, kSize, kSize).to_come);
    const RenderFailure* told = s.w->get<RenderFailure>(id);
    REQUIRE(told);
    CHECK(std::string(told->why) == "nothing can be made of it");
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: an entity whose description is cleared isn't drawn any more") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    const Id shown = s.square({16, 16, 0}, 8, kBlue);
    s.w->step();
    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    Renderer r(*s.w, *d, s.lib.order());
    CHECK(render_whole(*s.w, r, unit_view(), target, kSize, kSize).drawn == 1);
    check_pixel(read_image(*d, target), 16, 16, kBlue);
    s.w->set(shown, RenderDescription{});
    s.w->step();
    const RenderResult cleared = r.render(unit_view(), target, kSize, kSize);
    CHECK(cleared.drawn == 0);
    CHECK(cleared.refused.size() == 1);
    check_pixel(read_image(*d, target), 16, 16, kClear);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene: one Renderer matches a fresh Renderer after incremental board changes") {
    Device* d = scene_device();
    if (!d) return;
    Scene s;
    s.use_gpu_scene();
    std::vector<char> font = inter_font();
    REQUIRE(!font.empty());
    Hash128 font_hash = text::add_font(*s.w, font.data(), font.size());

    Id parent = s.w->create(s.lib.root());
    Placement parent_at;
    parent_at.pos = {8, 8, 0};
    s.w->set(parent, parent_at);
    Id destination = s.w->create(s.lib.root());
    Placement destination_at;
    destination_at.pos = {38, 32, 0};
    s.w->set(destination, destination_at);
    auto child_stroke = [&](Id parent, std::initializer_list<Vec2> points, Vec3d at) {
        Placement placement;
        placement.pos = at;
        return ink::create(*s.w, pen_path(points), even_brush(3, kBlue), {}, placement, parent);
    };
    Id removed = child_stroke(parent, {{0, 0}, {12, 0}}, {0, 8, 0});
    Id reparented = child_stroke(parent, {{0, 0}, {12, 6}}, {0, 20, 0});
    child_stroke(parent, {{0, 0}, {12, 0}}, {0, 32, 0});
    child_stroke(destination, {{0, 0}, {10, 0}}, {0, 0, 0});
    text::Style style;
    style.size = 8;
    Placement text_at;
    text_at.pos = {2, 40, 0};
    Id label = text::create(*s.w, "A", font_hash, style, text_at, parent);
    s.w->step();
    const WorldPlacement* initial_label = s.w->get<WorldPlacement>(label);
    REQUIRE(initial_label);
    Vec3d initial_label_pos = initial_label->pos;

    DeviceHandle incremental_target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    REQUIRE(incremental_target != kNoHandle);
    Renderer incremental(*s.w, *d, s.lib.order());
    Hash128 scene = put(*s.w, scene_description(s.scene_cull, s.scene_draw, incremental.scene().kinds()));
    incremental.set_scene(scene);
    RenderResult first = render_whole(*s.w, incremental, unit_view(), incremental_target, kSize, kSize);
    CHECK(first.refused.empty());
    CHECK(first.scene_items > 0);
    CHECK(covered(read_image(*d, incremental_target)) > 0);

    Placement moved_parent = *s.w->get<Placement>(parent);
    moved_parent.pos.x += 8;
    moved_parent.pos.y += 4;
    s.w->set(parent, moved_parent);
    s.w->destroy(removed);
    REQUIRE(s.w->set_parent(reparented, destination));
    text::set_text(*s.w, label, "A longer label");
    stroke(s, {{20, 8}, {30, 8}}, 3, {0, 1, 0, 1});
    s.w->step();
    const WorldPlacement* moved_label = s.w->get<WorldPlacement>(label);
    REQUIRE(moved_label);
    CHECK(moved_label->pos.x == doctest::Approx(initial_label_pos.x + 8));
    CHECK(moved_label->pos.y == doctest::Approx(initial_label_pos.y + 4));
    CHECK(s.w->parent(reparented) == destination);
    CHECK(text::get_text(*s.w, label) == "A longer label");

    RenderResult updated = incremental.render(unit_view(), incremental_target, kSize, kSize);
    CHECK(updated.refused.empty());
    CHECK(updated.scene_items > 0);
    Image incremental_image = read_image(*d, incremental_target);
    CHECK(covered(incremental_image) > 0);

    DeviceHandle fresh_target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    REQUIRE(fresh_target != kNoHandle);
    Renderer fresh(*s.w, *d, s.lib.order());
    fresh.set_scene(scene);
    RenderResult reference = render_whole(*s.w, fresh, unit_view(), fresh_target, kSize, kSize);
    CHECK(reference.refused.empty());
    CHECK(reference.scene_items == updated.scene_items);
    Image fresh_image = read_image(*d, fresh_target);
    CHECK(covered(fresh_image) > 0);
    check_close(incremental_image, fresh_image, "incremental Renderer versus fresh Renderer");
    d->destroy(incremental_target);
    d->destroy(fresh_target);
    check_clean();
}

TEST_CASE("scene: GPU cull scan handles more than 65,536 mostly culled items") {
    Device* d = scene_device();
    if (!d) return;
    constexpr uint32_t kOffscreenItems = 65536;
    Scene s;
    s.use_gpu_scene();
    stroke(s, {{8, 32}, {56, 32}}, 4, kBlue);
    Placement far;
    far.pos = {1000, 1000, 0};
    Id seed = ink::create(*s.w, pen_path({{0, 0}, {10, 0}}), even_brush(2, kBlue), {}, far, s.lib.root());
    s.w->step();

    bool copies_created = true;
    for (uint32_t i = 1; i < kOffscreenItems; ++i)
        if (!bool(s.w->copy(seed, s.lib.root()))) {
            copies_created = false;
            break;
        }
    REQUIRE(copies_created);
    s.w->step();

    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    REQUIRE(target != kNoHandle);
    Renderer renderer(*s.w, *d, s.lib.order());
    renderer.set_scene(put(*s.w, scene_description(s.scene_cull, s.scene_draw, renderer.scene().kinds())));
    RenderResult result = render_whole(*s.w, renderer, unit_view(), target, kSize, kSize);
    REQUIRE(result.refused.empty());
    CHECK(result.scene_items == kOffscreenItems + 1);
    Image image = read_image(*d, target);
    CHECK(covered(image) > 0);
    CHECK(covered(image) < int(kSize * kSize / 2));
    check_pixel(image, 32, 32, working_colour(kBlue));
    check_pixel(image, 4, 4, kClear);
    d->destroy(target);
    check_clean();
}

TEST_CASE("scene cover: outlines drawn by bands match each item's whole box exactly, at any zoom and tilt") {
    Device* d = scene_device();
    if (!d) return;
    const std::pair<const char*, ViewParams> views[] = {
        {"unit", unit_view()},
        {"near", {{kSize / 2.0, kSize / 2.0, 0}, kNearZoom, {float(kSize), float(kSize)}, 1}},
        {"far", {{kSize / 2.0, kSize / 2.0, 0}, kFarZoom, {float(kSize), float(kSize)}, 1}},
    };
    for (const CoverContent& content : kCoverContents) {
        Scene s;
        s.use_gpu_scene();
        content.make(s);
        s.w->step();
        Hash128 bands = s.scene_draw, whole = gpu::shader(*s.w, "scene_whole");
        int pixels = 0;
        for (const auto& [view_name, view] : views) {
            std::string scene = std::string("scene-cover-") + content.name + "-" + view_name;
            s.scene_draw = whole;
            Image want = draw(s, *d, view, scene + "-whole");
            pixels += covered(want);
            std::optional<gpu::Invocations> by_whole = invocations_drawing(s, *d, view);
            s.scene_draw = bands;
            check_same(draw(s, *d, view, scene), want, scene + " by bands");
            std::optional<gpu::Invocations> by_cover = invocations_drawing(s, *d, view);
            // Thin strokes at one pixel per unit are what the cover is for: far fewer pixels run hb-gpu's curves.
            if (by_whole && by_cover && content.make == cover_strokes && view.zoom == 1) {
                INFO(scene << ": " << by_cover->fragment << " fragments against " << by_whole->fragment);
                CHECK(by_cover->fragment < by_whole->fragment);
            }
        }
        INFO(content.name);
        CHECK(pixels > 0);
    }
    check_clean();
}

namespace {

// The R3 gate runs only where DV_SCENE_BENCH lists stroke counts, on a real GPU: the Metal runner, Kaggle or the node.
constexpr const char* kSceneBench = "DV_SCENE_BENCH";
// An iPad Pro 12.9-inch screen of handwriting-sized strokes, all on screen.
constexpr uint32_t kGateWidth = 2732, kGateHeight = 2048;
constexpr int kGateSamples = 60, kGateFrames = 30, kGateTimedFrames = 10;
constexpr float kGateStep = 1.5f, kGateBrush = 3, kGateTurn = 0.5f, kGateAlpha = 0.8f;
constexpr double kMsPerSecond = 1000;

std::vector<int> gate_counts() {
    std::vector<int> out;
    std::stringstream list(std::getenv(kSceneBench) ? std::getenv(kSceneBench) : "");
    for (std::string n; std::getline(list, n, ',');)
        if (!n.empty()) out.push_back(std::stoi(n));
    return out;
}

// Strokes wandering from random starts, the same for every run.
void gate_strokes(Scene& s, int n) {
    uint64_t seed = 1;
    auto unit = [&] {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return float(seed >> 40) / float(1u << 24);
    };
    for (int i = 0; i < n; ++i) {
        float x = unit() * kGateWidth, y = unit() * kGateHeight, heading = unit() * 6.2831853f;
        std::vector<ink::Sample> samples;
        for (int k = 0; k < kGateSamples; ++k) {
            ink::Sample p;
            p.x = x;
            p.y = y;
            p.t = float(k) * kSampleMs;
            samples.push_back(p);
            heading += (unit() - 0.5f) * kGateTurn;
            x += std::cos(heading) * kGateStep;
            y += std::sin(heading) * kGateStep;
        }
        ink::create(*s.w, samples, even_brush(kGateBrush, {0, 0, 0, kGateAlpha}), {}, Placement{}, s.lib.root());
    }
}

double ms_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() * kMsPerSecond;
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

// One frame's GPU time per step name, steps of one name added up, in the order the names first ran.
struct FrameSteps {
    std::vector<std::string> order;
    std::map<std::string, double> ms;
    double total = 0;
};

FrameSteps frame_steps() {
    FrameSteps out;
    for (const gpu::Step& s : gpu::step_times()) {
        if (!out.ms.count(s.name)) out.order.push_back(s.name);
        out.ms[s.name] += s.ms;
        out.total += s.ms;
    }
    return out;
}

std::string on_gpu(const FrameSteps& f) {
    if (f.order.empty()) return {};
    std::ostringstream out;
    out << " (" << f.total << " ms on the GPU)";
    return out.str();
}

// Median GPU time of the frame and each step over timed frames, and fragments, where the backend reports them.
std::string gate_steps(Renderer& r, const ViewParams& view, DeviceHandle target) {
    gpu::time_steps(true);
    std::vector<std::string> order;
    std::map<std::string, std::vector<double>> per_step;
    std::vector<double> totals, fragments;
    for (int f = 0; f < kGateTimedFrames; ++f) {
        r.render(view, target, kGateWidth, kGateHeight);
        if (std::optional<gpu::Invocations> n = gpu::invocations()) fragments.push_back(double(n->fragment));
        FrameSteps frame = frame_steps();
        for (const std::string& name : frame.order) {
            if (!per_step.count(name)) order.push_back(name);
            per_step[name].push_back(frame.ms[name]);
        }
        totals.push_back(frame.total);
    }
    gpu::time_steps(false);
    if (order.empty()) return "this backend does not time steps";
    std::ostringstream out;
    out << "GPU p50 " << median(totals) << " ms:";
    for (const std::string& name : order) out << " " << name << " " << median(per_step[name]) << " ms;";
    if (!fragments.empty()) out << " " << uint64_t(median(fragments)) << " fragments";
    return out.str();
}

} // namespace

TEST_CASE("scene bench: frame time of thousands of see-through strokes, the R3 gate" * doctest::skip(!gpu::env_on(kSceneBench))) {
    Device* d = scene_device();
    REQUIRE(d);
    for (int n : gate_counts()) {
        Scene s;
        s.use_gpu_scene();
        gate_strokes(s, n);
        s.w->step();
        DeviceHandle target = d->create_texture({kGateWidth, kGateHeight, kWorkingFormat, kUseAttachment | kUseSampled});
        Renderer r(*s.w, *d, s.lib.order());
        r.set_scene(put(*s.w, scene_description(s.scene_cull, s.scene_draw, r.scene().kinds())));
        ViewParams view{{kGateWidth / 2.0, kGateHeight / 2.0, 0}, 1, {float(kGateWidth), float(kGateHeight)}, 1};
        gpu::time_steps(true);
        auto start = std::chrono::steady_clock::now();
        RenderResult first = render_whole(*s.w, r, view, target, kGateWidth, kGateHeight);
        double first_ms = ms_since(start);
        FrameSteps first_steps = frame_steps();
        gpu::time_steps(false);
        check_drew(first, 0, uint32_t(n));
        std::vector<double> ms;
        for (int f = 0; f < kGateFrames; ++f) {
            start = std::chrono::steady_clock::now();
            r.render(view, target, kGateWidth, kGateHeight);
            ms.push_back(ms_since(start));
        }
        std::sort(ms.begin(), ms.end());
        double atlas_mb = double(r.scene().atlas().end()) * sizeof(Texel) / double(1 << 20);
        MESSAGE("R3 gate: " << n << " strokes at " << kGateWidth << "x" << kGateHeight << ": first frame " << first_ms << " ms"
                            << on_gpu(first_steps) << ", then p50 " << ms[ms.size() / 2] << " ms, p90 " << ms[ms.size() * 9 / 10]
                            << " ms, max " << ms.back() << " ms; atlas " << atlas_mb << " MB");
        MESSAGE("R3 gate steps by bands: " << n << " strokes: " << gate_steps(r, view, target));
        r.set_scene(put(*s.w, scene_description(s.scene_cull, gpu::shader(*s.w, "scene_whole"), r.scene().kinds())));
        render_whole(*s.w, r, view, target, kGateWidth, kGateHeight);
        MESSAGE("R3 gate steps by whole boxes: " << n << " strokes: " << gate_steps(r, view, target));
        d->destroy(target);
    }
    check_clean();
}
