#include <doctest/doctest.h>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>

#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/renderer.hpp"
#include "render/slang_compiler.hpp"
#include "render/vulkan_device.hpp"
#include "test_world.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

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

bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::string(v) != "0";
}

// One device for the whole run. With DV_REQUIRE_GPU (CI) a missing device, or validation asked for but not on,
// fails; elsewhere the GPU tests are skipped.
VulkanDevice* device() {
    static std::unique_ptr<VulkanDevice> d;
    static bool tried = false;
    if (!tried) {
        tried = true;
        std::string error;
        bool validate = env_on("DV_VULKAN_VALIDATION"), required = env_on("DV_REQUIRE_GPU");
        d = VulkanDevice::open({validate, ""}, &error);
        if (d) MESSAGE("Vulkan device: " << d->description() << (d->validating() ? ", validating" : ""));
        else if (required) FAIL("no Vulkan device: " << error);
        else MESSAGE("GPU tests skipped: " << error);
        if (d && validate && required && !d->validating()) FAIL("validation asked for, but the Khronos validation layer is not installed");
    }
    return d.get();
}

// A test shader from shaders/test, compiled once for the run.
const Compiled& test_shader(const std::string& name) {
    static SlangCompiler compiler({DV_SHADERS_DIR});
    static std::map<std::string, Compiled> compiled;
    auto it = compiled.find(name);
    if (it != compiled.end()) return it->second;
    std::ifstream f(std::string(DV_SHADERS_DIR) + "/test/" + name + ".slang");
    std::stringstream src;
    src << f.rdbuf();
    std::string error;
    std::optional<Compiled> c = compiler.compile(name, src.str(), &error);
    REQUIRE_MESSAGE(c, error);
    return compiled.emplace(name, std::move(*c)).first->second;
}

Hash128 store_shader(World& w, const std::string& name) {
    Compiled c = test_shader(name);
    return store(w, c);
}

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
Description fill(Hash128 shader, Resource color) {
    Description d;
    d.resources = {world_resource("target", Kind::Texture, Source::Target), world_resource("view", Kind::Buffer, Source::View),
                   world_resource("element", Kind::Buffer, Source::Element), std::move(color)};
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

struct Scene {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Hash128 shader;
    Hash128 tinted;
    Scene() {
        lib.open();
        shader = store_shader(*w, "fill");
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

Image draw(Scene& s, VulkanDevice& d, const ViewParams& view, RenderResult* result = nullptr) {
    DeviceHandle target = d.create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
    Renderer r(*s.w, d);
    RenderResult res = r.render(view, target, kSize, kSize);
    if (result) *result = res;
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

void check_clean(VulkanDevice& d) {
    INFO(d.first_validation_error());
    CHECK(d.validation_errors() == 0);
}

constexpr Vec4 kClear{0, 0, 0, 0};
constexpr Vec4 kBlue{0, 0, 1, 1};
constexpr Vec4 kHalfRed{0.5f, 0, 0, 0.5f};
constexpr Vec4 kRedOverBlue{0.5f, 0, 0.5f, 1};

} // namespace

TEST_CASE("vulkan: an element fills its bounds on a transparent board") {
    VulkanDevice* d = device();
    if (!d) return;
    Scene s;
    s.square({16, 16, 0}, 8, kBlue);
    s.w->step();
    Image img = draw(s, *d, unit_view());
    check_pixel(img, 8, 8, kBlue);
    check_pixel(img, 23, 23, kBlue);
    check_pixel(img, 7, 8, kClear);
    check_pixel(img, 24, 23, kClear);
    check_pixel(img, 40, 40, kClear);
    check_clean(*d);
}

TEST_CASE("vulkan: premultiplied colours blend Over in layer order, whatever order elements were made in") {
    VulkanDevice* d = device();
    if (!d) return;
    Scene s;
    s.square({24, 24, 0}, 8, kHalfRed, 1);
    s.square({16, 16, 0}, 8, kBlue, 0);
    s.w->step();
    Image img = draw(s, *d, unit_view());
    check_pixel(img, 10, 10, kBlue);
    check_pixel(img, 20, 20, kRedOverBlue);
    check_pixel(img, 30, 30, kHalfRed);
    check_clean(*d);
}

TEST_CASE("vulkan: within a layer, elements made later draw on top") {
    VulkanDevice* d = device();
    if (!d) return;
    Scene s;
    s.square({16, 16, 0}, 8, kBlue);
    s.square({24, 24, 0}, 8, kHalfRed);
    s.w->step();
    check_pixel(draw(s, *d, unit_view()), 20, 20, kRedOverBlue);
}

TEST_CASE("vulkan: a board point lands on the pixel the input convention gives, near and far from the origin") {
    VulkanDevice* d = device();
    if (!d) return;
    for (Vec3d camera : {Vec3d{3.25, -7.5, 0}, Vec3d{1e7, -3e6, 0}}) {
        ViewParams view{camera, 2.f, {kSize / 2.f, kSize / 2.f}, 2.f};
        Scene s;
        Vec3d point = board_of(view, {20.5f, 41.5f});
        Vec2 pixel = pixel_of(view, point);
        CHECK(pixel.x == doctest::Approx(20.5));
        CHECK(pixel.y == doctest::Approx(41.5));
        s.square(point, 0.125f, kBlue);
        s.w->step();
        Image img = draw(s, *d, view);
        check_pixel(img, 20, 41, kBlue);
        check_pixel(img, 19, 41, kClear);
        check_pixel(img, 21, 41, kClear);
        check_pixel(img, 20, 40, kClear);
        check_pixel(img, 20, 42, kClear);
    }
    check_clean(*d);
}

TEST_CASE("vulkan: elements outside the view are not drawn") {
    VulkanDevice* d = device();
    if (!d) return;
    Scene s;
    Id inside = s.square({16, 16, 0}, 8, kBlue);
    s.square({500, 500, 0}, 8, kBlue);
    s.w->step();
    Renderer r(*s.w, *d);
    CHECK(r.visible(unit_view(), kSize, kSize) == std::vector<Id>{inside});
}

TEST_CASE("vulkan: a payload is bound through the bytes view") {
    VulkanDevice* d = device();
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
    check_pixel(draw(s, *d, unit_view()), 16, 16, green);
    check_clean(*d);
}

TEST_CASE("vulkan: an element the device cannot draw is refused by name and the others are still drawn") {
    VulkanDevice* d = device();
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
    Image img = draw(s, *d, unit_view(), &result);
    CHECK(result.drawn == 1);
    REQUIRE(result.refused.size() == 1);
    CHECK(result.refused[0].element == refused);
    CHECK(result.refused[0].reason == "this device has no payload view dv.unknown");
    check_pixel(img, 16, 16, kBlue);
    check_pixel(img, 40, 40, kClear);
}

TEST_CASE("vulkan: a persistent buffer keeps what a compute pass wrote, from one rendering to the next") {
    VulkanDevice* d = device();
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
    REQUIRE(validate(count).empty());
    Hash128 h = put(*s.w, count);
    Id id = s.square({16, 16, 0}, 8, kClear, 0, h);
    s.w->step();

    DeviceHandle target = d->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment});
    Renderer r(*s.w, *d);
    for (int i = 0; i < 2; ++i) CHECK(r.render(unit_view(), target, kSize, kSize).drawn == 1);
    DeviceHandle buffer = r.persistent(id, h, "counter");
    REQUIRE(buffer != kNoHandle);
    std::vector<std::byte> out;
    REQUIRE(d->read_buffer(buffer, 0, 4, out));
    uint32_t n;
    std::memcpy(&n, out.data(), 4);
    CHECK(n == 2 * kSize);
    d->destroy(target);
    check_clean(*d);
}

TEST_CASE("vulkan: an image payload is drawn through the image view, in the working space") {
    VulkanDevice* d = device();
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
    p.shader = store_shader(*s.w, "image");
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

    auto working = [&](int texel) {
        std::vector<std::byte> px = srgb8_to_working(std::span(texels + texel * 4, 4));
        uint16_t h[4];
        std::memcpy(h, px.data(), sizeof(h));
        return Vec4{from_half(h[0]), from_half(h[1]), from_half(h[2]), from_half(h[3])};
    };
    Image img = draw(s, *d, unit_view());
    check_pixel(img, 10, 10, working(0));
    check_pixel(img, 20, 10, working(1));
    check_pixel(img, 10, 20, working(2));
    check_pixel(img, 20, 20, kClear);
    check_pixel(img, 30, 30, kClear);
    check_clean(*d);
}
