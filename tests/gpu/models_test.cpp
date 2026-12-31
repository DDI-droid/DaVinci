#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/render/renderer.hpp"
#include "gltf.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "slow_files.hpp"
#include "stb_image_write.h"
#include "test_world.hpp"

// Models as every backend draws them: Vulkan on lavapipe, and Metal on the macOS runner, whose pictures must match lavapipe's.
namespace modelstest {
struct Paint {
    dv::Hash128 rgba;
};
} // namespace modelstest

DV_FIELDS(modelstest::Paint, rgba)

using namespace dv;
using namespace dv::render;

namespace {

constexpr uint32_t kSide = 64;
constexpr const char *kRed = "1,0,0,1", *kGreen = "0,1,0,1", *kBlue = "0,0,1,1";

struct Picture {
    std::vector<float> rgba;
    Vec4 at(uint32_t x, uint32_t y) const {
        const float* p = &rgba[(size_t(y) * kSide + x) * 4];
        return {p[0], p[1], p[2], p[3]};
    }
};

// Which light a pixel shows most of, or that it shows nothing or something see-through.
char colour_at(const Picture& p, uint32_t x, uint32_t y) {
    const Vec4 c = p.at(x, y);
    if (c.w == 0) return '.';
    if (c.w < 0.99f) return '?';
    const float most = std::max({c.x, c.y, c.z});
    if (most < 0.4f) return '0';
    return most == c.x ? 'r' : most == c.y ? 'g' : 'b';
}

// A board of 64 by 64 points on as many pixels, whose models the library draws.
struct Board {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Device& device;
    DeviceHandle target = device.create_texture({kSide, kSide, kWorkingFormat, kUseAttachment | kUseSampled});
    std::unique_ptr<Renderer> renderer;
    const ViewParams view{{kSide / 2, kSide / 2, 0}, 1, {kSide, kSide}, 1};

    explicit Board(Device& d) : device(d) {
        lib.open();
        SceneShaders shaders;
        shaders.models = put(*w, model_description(gpu::library_shader(*w, "model")));
        w->set(w->create(), shaders);
        renderer = std::make_unique<Renderer>(*w, device, lib.order());
    }
    ~Board() {
        renderer.reset();
        device.destroy(target);
        CHECK(gpu::problems() == "");
    }
    Id show(const std::vector<std::byte>& file, Vec3d at = {kSide / 2, kSide / 2, 0}, float scale = 1) {
        Placement p;
        p.pos = at;
        p.scale = {scale, scale, scale};
        const Id id = model::create(*w, file.data(), file.size(), p, lib.root());
        load_all(*w);
        return id;
    }
    // Until its mesh is made, and nothing of that is on the device yet.
    void show_instead(Id id, const std::vector<std::byte>& file) {
        model::Model m = *w->get<model::Model>(id);
        const Hash128 before = m.mesh;
        m.file = w->payloads().put(file.data(), file.size(), w->step_number());
        w->set(id, m);
        for (int i = 0; i < 10000 && w->get<model::Model>(id)->mesh == before; ++i) {
            w->step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(w->get<model::Model>(id)->mesh != before);
    }
    void turn(Id id, Vec3 axis, float degrees) {
        const float half = degrees * std::numbers::pi_v<float> / 360, s = std::sin(half);
        Placement p = *w->get<Placement>(id);
        p.rot = {axis.x * s, axis.y * s, axis.z * s, std::cos(half)};
        w->set(id, p);
        w->step();
    }
    RenderResult render(const RenderOptions& options = {}) { return render_whole(*w, *renderer, view, target, kSide, kSide, options); }
    // One frame, with what is here by then.
    RenderResult frame() { return renderer->render(view, target, kSide, kSide); }
    // Its pixels, which the exchange compares under this name; none compares nothing.
    Picture draw(const std::string& name = {}) {
        for (const Refusal& r : render().refused) FAIL_CHECK("refused: " << r.reason);
        return read(name);
    }
    Picture read(const std::string& name = {}) {
        std::vector<std::byte> bytes;
        REQUIRE(device.read_texture(target, bytes));
        Picture p;
        for (size_t i = 0; i < bytes.size(); i += 2) {
            uint16_t half;
            std::memcpy(&half, bytes.data() + i, sizeof(half));
            p.rgba.push_back(from_half(half));
        }
        if (!name.empty()) gpu::exchange_image(name, p.rgba, kSide);
        return p;
    }
};

// Four squares of one colour each, as a PNG of `side` pixels each way.
std::vector<unsigned char> quarters(std::array<std::array<uint8_t, 4>, 4> colours, int side = 8) {
    std::vector<uint8_t> rgba;
    const int half = side / 2;
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) rgba.insert(rgba.end(), colours[size_t(y / half * 2 + x / half)].begin(), colours[size_t(y / half * 2 + x / half)].end());
    std::vector<unsigned char> out;
    const auto take = [](void* to, void* data, int n) {
        const auto* from = static_cast<const unsigned char*>(data);
        static_cast<std::vector<unsigned char>*>(to)->insert(static_cast<std::vector<unsigned char>*>(to)->end(), from, from + n);
    };
    stbi_write_png_to_func(take, &out, side, side, 4, rgba.data(), side * 4);
    return out;
}

constexpr std::array<uint8_t, 4> kRedTexel{255, 0, 0, 255}, kBlueTexel{0, 0, 255, 255};

// A card 24 wide whose left side is at `left`, with a picture of one colour.
std::vector<std::byte> card(float left, std::array<uint8_t, 4> colour, int side) {
    const std::string picture = R"({"pbrMetallicRoughness":{"metallicFactor":0,"baseColorTexture":{"index":0}}})";
    return gltf::glb({gltf::rectangle({left, -16}, {left + 24, 16}, 0, picture)}, {quarters({colour, colour, colour, colour}, side)});
}
// Large enough that its mesh is ready some frames before it is decoded.
constexpr int kLargePicture = 2048;

// A box around the origin, each side a colour of its own: red in front, green to the right, blue on top.
std::vector<std::byte> box(float half) {
    const auto side = [&](const char* colour, std::vector<Vec3> at) {
        gltf::Part p;
        for (Vec3& v : at) v = {v.x * half, v.y * half, v.z * half};
        p.at = std::move(at);
        p.indices = {0, 1, 2, 0, 2, 3};
        p.material = gltf::colour(colour);
        return p;
    };
    return gltf::glb({side(kRed, {{-1, -1, 1}, {1, -1, 1}, {1, 1, 1}, {-1, 1, 1}}), side("1,1,0,1", {{-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1}}),
                      side(kGreen, {{1, -1, 1}, {1, -1, -1}, {1, 1, -1}, {1, 1, 1}}), side("0,1,1,1", {{-1, -1, 1}, {-1, -1, -1}, {-1, 1, -1}, {-1, 1, 1}}),
                      side(kBlue, {{-1, 1, 1}, {1, 1, 1}, {1, 1, -1}, {-1, 1, -1}}), side("1,0,1,1", {{-1, -1, 1}, {1, -1, 1}, {1, -1, -1}, {-1, -1, -1}})});
}

// Fills the target with blue, as an agent's own look for an entity.
Hash128 agents_look(World& w) {
    const auto from_world = [](const char* name, Kind kind, Source source) {
        Resource r;
        r.name = name;
        r.kind = kind;
        r.origin = Origin::World;
        r.world.source = source;
        return r;
    };
    Resource colour;
    colour.name = "color";
    colour.origin = Origin::Constant;
    const Vec4 blue{0, 0, 1, 1};
    colour.data.resize(sizeof(blue));
    std::memcpy(colour.data.data(), &blue, sizeof(blue));
    Description d;
    d.resources = {from_world("target", Kind::Texture, Source::Target), from_world("view", Kind::Buffer, Source::View), from_world("element", Kind::Buffer, Source::Element), colour};
    Pipeline p;
    p.shader = gpu::shader(w, "fill");
    p.vertex = "bounds_vertex";
    p.fragment = "solid_fragment";
    p.topology = Topology::TriangleStrip;
    d.pipelines = {p};
    Command c;
    c.pipeline = 0;
    c.binds = {{"view", 1}, {"element", 2}, {"color", 3}};
    c.count[0] = Count::of(4);
    Pass pass;
    pass.name = "fill";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {c};
    d.passes = {pass};
    return put(w, d);
}

Device* scene_device() { return gpu::draws_scenes() ? gpu::device() : nullptr; }

} // namespace

TEST_CASE("model scene: a small one shows in its box, upright") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(gltf::glb({gltf::rectangle({-20, -20}, {20, 20}, 0, gltf::colour(kRed)), gltf::rectangle({-16, 4}, {-4, 16}, 4, gltf::colour(kGreen))}));
    const Picture p = b.draw("model-small");
    CHECK(colour_at(p, 22, 22) == 'g');
    CHECK(colour_at(p, 42, 22) == 'r');
    CHECK(colour_at(p, 22, 42) == 'r');
    const Bounds* bounds = b.w->get<Bounds>(id);
    REQUIRE(bounds);
    CHECK(bounds->min.x == -20);
    CHECK(bounds->max.y == 20);
    CHECK(colour_at(p, 12, 12) == 'r');
    CHECK(colour_at(p, 51, 51) == 'r');
    CHECK(colour_at(p, 11, 32) == '.');
    CHECK(colour_at(p, 32, 52) == '.');
}

TEST_CASE("model scene: returning after three seconds away shows the model in the first frame") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    b.show(card(-12, kRedTexel, 8));
    REQUIRE(colour_at(b.draw(), 32, 32) == 'r');
    ViewParams away = b.view;
    away.camera.x += 130;
    for (int i = 0; i < 360; ++i) b.renderer->render(away, b.target, kSide, kSide);
    b.frame();
    CHECK(colour_at(b.read(), 32, 32) == 'r');
}

TEST_CASE("model scene: a model just outside the view is ready before it enters") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    b.show(card(-12, kRedTexel, 8), {112, 32, 0});
    for (int i = 0; i < 360; ++i) {
        b.w->step();
        b.frame();
    }
    ViewParams next = b.view;
    next.camera.x += 80;
    b.renderer->render(next, b.target, kSide, kSide);
    CHECK(colour_at(b.read(), 32, 32) == 'r');
}

TEST_CASE("model scene: a prewarmed model stays ready between the two distances without being drawn") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    b.show(card(-12, kRedTexel, 8), {112, 32, 0});
    for (int i = 0; i < 360; ++i) {
        b.w->step();
        b.frame();
    }
    const RenderStats ready = b.renderer->stats();
    REQUIRE(ready.descriptions > 0);
    REQUIRE(ready.shaders > 0);
    ViewParams away = b.view;
    away.camera.x += 210;
    for (int i = 0; i < 360; ++i) {
        b.w->step();
        b.renderer->render(away, b.target, kSide, kSide);
    }
    CHECK(b.renderer->stats().descriptions >= ready.descriptions);
    CHECK(b.renderer->stats().shaders >= ready.shaders);
    ViewParams shown = b.view;
    shown.camera.x += 80;
    b.renderer->render(shown, b.target, kSide, kSide);
    CHECK(colour_at(b.read(), 32, 32) == 'r');
}

TEST_CASE("model scene: an agent's payload stays ready outside the view within the wider distance") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(card(-12, kRedTexel, 8));
    Description look = *get(*b.w, agents_look(*b.w));
    Resource& color = look.resources[3];
    color = {};
    color.name = "color";
    color.kind = Kind::Buffer;
    color.origin = Origin::World;
    color.world.source = Source::Payload;
    color.world.type = Reflect<modelstest::Paint>::name;
    color.world.field = "rgba";
    color.world.view = kBytesView;
    const Vec4 blue{0, 0, 1, 1};
    b.w->set(id, modelstest::Paint{b.w->payloads().put(&blue, sizeof(blue), b.w->step_number())});
    b.w->set(id, RenderDescription{put(*b.w, look)});
    b.w->step();
    REQUIRE(colour_at(b.draw(), 32, 32) == 'b');
    for (uint64_t i = 0; i <= kKeepRenderings; ++i) b.frame();
    const size_t payloads = b.renderer->stats().payloads;
    REQUIRE(payloads > 0);
    ViewParams away = b.view;
    away.camera.x += 130;
    for (int i = 0; i < 360; ++i) b.renderer->render(away, b.target, kSide, kSide);
    CHECK(b.renderer->stats().payloads == payloads);
    b.frame();
    CHECK(colour_at(b.read(), 32, 32) == 'b');
}

TEST_CASE("model scene: a model beyond the wider distance releases its device payloads") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    b.show(card(-12, kRedTexel, 8));
    REQUIRE(colour_at(b.draw(), 32, 32) == 'r');
    REQUIRE(b.renderer->stats().payloads > 0);
    ViewParams far = b.view;
    far.camera.x += 1000;
    for (int i = 0; i < 360; ++i) b.renderer->render(far, b.target, kSide, kSide);
    CHECK(b.renderer->stats().payloads == 0);
}

TEST_CASE("model scene: nearer parts cover farther ones, also after a turn") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(gltf::glb({gltf::rectangle({-16, -16}, {16, 16}, 5, gltf::colour(kRed)), gltf::rectangle({-16, -16}, {16, 16}, -5, gltf::colour(kGreen))}));
    CHECK(colour_at(b.draw("model-front"), 32, 32) == 'r');
    b.turn(id, {0, 1, 0}, 180);
    CHECK(colour_at(b.draw("model-back"), 32, 32) == 'g');

    b.w->destroy(id);
    const Id cube = b.show(box(14));
    CHECK(colour_at(b.draw("model-box"), 32, 32) == 'r');
    // Its right side comes to the front, then its top.
    b.turn(cube, {0, 1, 0}, 90);
    CHECK(colour_at(b.draw("model-box-right"), 32, 32) == 'g');
    b.turn(cube, {1, 0, 0}, 90);
    CHECK(colour_at(b.draw("model-box-top"), 32, 32) == 'b');
    b.turn(cube, {0.6f, 0.8f, 0}, 40);
    b.draw("model-box-askew");
}

TEST_CASE("model scene: pictures, glow and see-through parts look as the file says") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const std::vector<unsigned char> painted = quarters({{{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}}});
    const std::vector<unsigned char> holes = quarters({{{0, 0, 255, 255}, {0, 0, 255, 0}, {0, 0, 255, 0}, {0, 0, 255, 255}}});
    const std::string picture = R"({"pbrMetallicRoughness":{"metallicFactor":0,"baseColorTexture":{"index":0}}})";
    const std::string cut = R"({"pbrMetallicRoughness":{"metallicFactor":0,"baseColorTexture":{"index":1}},"alphaMode":"MASK","alphaCutoff":0.5})";
    // The see-through ones come first in the file and are drawn last.
    b.show(gltf::glb({gltf::rectangle({4, 4}, {28, 28}, 6, gltf::colour("0,1,0,0.5", R"(,"alphaMode":"BLEND")")), gltf::rectangle({-28, -28}, {-4, -4}, 6, cut),
                      gltf::rectangle({-28, 4}, {-4, 28}, 0, picture), gltf::rectangle({4, 4}, {28, 16}, 0, gltf::colour(kRed)),
                      gltf::rectangle({-28, -28}, {-4, -4}, 0, gltf::colour(kRed)),
                      gltf::rectangle({4, -28}, {28, -4}, 0, gltf::colour("0,0,0,1", R"(,"emissiveFactor":[0,0,1])"))},
                     {painted, holes}));
    const Picture p = b.draw("model-look");
    CHECK(colour_at(p, 8, 8) == 'r');
    CHECK(colour_at(p, 24, 8) == 'g');
    CHECK(colour_at(p, 8, 24) == 'b');
    CHECK(p.at(24, 24).x > 0.7f);
    CHECK(p.at(24, 24).z > 0.7f);
    // Green glass, over nothing and over red.
    CHECK(p.at(48, 8).w == doctest::Approx(0.5).epsilon(0.01));
    CHECK(p.at(48, 8).y > 0.3f);
    CHECK(p.at(48, 24).w == doctest::Approx(1).epsilon(0.01));
    CHECK(p.at(48, 24).x > 0.3f);
    CHECK(p.at(48, 24).y > 0.3f);
    CHECK(colour_at(p, 8, 40) == 'b');
    CHECK(colour_at(p, 24, 40) == 'r');
    CHECK(p.at(48, 48).z > 0.9f);
}

TEST_CASE("model scene: metal reflects in its own colour, rough and smooth differ, and what faces up is brighter than what faces down") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const auto surface = [](const char* metal, const char* rough) {
        return std::string(R"({"pbrMetallicRoughness":{"baseColorFactor":[1,0.6,0.1,1],"metallicFactor":)") + metal + R"(,"roughnessFactor":)" + rough + "}}";
    };
    // Each leans back by 45 degrees, so its reflection comes from above.
    const auto leaning = [&](float x, float y, float back, const std::string& material) {
        gltf::Part p = gltf::rectangle({x, y}, {x + 12, y + 12}, 0, material);
        p.at[2].z = p.at[3].z = -12 * back;
        return p;
    };
    b.show(gltf::glb({leaning(-28, 8, 1, surface("1", "0.2")), leaning(-6, 8, 1, surface("1", "0.9")), leaning(16, 8, 1, surface("0", "0.9")),
                      leaning(-28, -20, -1, surface("1", "0.2")), leaning(-6, -20, -1, surface("1", "0.9")), leaning(16, -20, -1, surface("0", "0.9"))}));
    const Picture p = b.draw("model-metal");
    const Vec4 smooth = p.at(10, 18), rough = p.at(32, 18), plain = p.at(54, 18);
    CHECK(std::abs(smooth.y - rough.y) > 0.05f);
    CHECK(rough.y > rough.z * 2);
    CHECK(plain.y > plain.z * 2);
    for (const uint32_t x : {10u, 32u, 54u}) CHECK(p.at(x, 18).y > p.at(x, 46).y + 0.1f);
}

TEST_CASE("model scene: a surface is as round as its normals say, and one without any shows its facets") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const char* clay = R"({"pbrMetallicRoughness":{"baseColorFactor":[0.7,0.5,0.4,1],"metallicFactor":0,"roughnessFactor":0.6}})";
    const Id ball = b.show(gltf::glb({gltf::ball({0, 0, 0}, 28, true, clay)}));
    const Picture round = b.draw("model-ball");
    b.w->destroy(ball);
    b.show(gltf::glb({gltf::ball({0, 0, 0}, 28, false, clay)}));
    // Not compared with the other backend: which facet has a pixel on the edge between two is up to the GPU.
    const Picture facets = b.draw();
    // From top to bottom through the middle: how much brighter or darker the next pixel is at most.
    const auto edge = [](const Picture& p) {
        float most = 0;
        for (uint32_t y = 12; y < 52; ++y) most = std::max(most, std::abs(p.at(33, y).y - p.at(33, y + 1).y));
        return most;
    };
    CHECK(round.at(33, 12).y > round.at(33, 52).y + 0.1f);
    CHECK(facets.at(33, 12).y > facets.at(33, 52).y + 0.1f);
    CHECK(edge(round) < edge(facets) / 2);
}

TEST_CASE("model scene: an agent's own look stays, one that can't be drawn says why and shows the library's, and without one that is back") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(gltf::glb({gltf::rectangle({-16, -16}, {16, 16}, 0, gltf::colour(kRed))}));
    const Hash128 own = agents_look(*b.w);
    b.w->set(id, RenderDescription{own});
    b.w->step();
    for (int i = 0; i < 3; ++i) CHECK(colour_at(b.draw(), 32, 32) == 'b');
    CHECK(b.w->get<RenderDescription>(id)->description == own);
    CHECK_FALSE(b.w->has<RenderFailure>(id));

    const char nonsense[] = "no description";
    const Hash128 broken = b.w->payloads().put(nonsense, sizeof(nonsense), b.w->step_number());
    b.w->set(id, RenderDescription{broken});
    b.w->step();
    b.render();
    CHECK(colour_at(b.read(), 32, 32) == 'r');
    REQUIRE(b.w->has<RenderFailure>(id));
    CHECK(b.w->get<RenderFailure>(id)->description == broken.lo);

    b.w->remove<RenderDescription>(id);
    b.w->step();
    CHECK(colour_at(b.draw(), 32, 32) == 'r');
}

TEST_CASE("model scene: one that a node is to draw is left to it while its picture is on the way, and drawn here while none comes") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(gltf::glb({gltf::rectangle({-16, -16}, {16, 16}, 0, gltf::colour(kRed))}));
    b.w->set(id, RenderOn{RenderMethod::NodeEncode});
    RenderOptions ipad;
    ipad.methods = 1u << uint32_t(RenderMethod::IPadNative);
    b.w->set(id, StreamSink{b.w->create()});
    b.w->step();
    CHECK(b.render(ipad).drawn == 0);
    b.w->set(id, RenderFailure{0, "no picture comes"});
    b.w->step();
    CHECK(b.render(ipad).drawn == 1);
    CHECK(colour_at(b.read(), 32, 32) == 'r');
    b.w->remove<RenderFailure>(id);
    b.w->remove<StreamSink>(id);
    b.w->step();
    CHECK(b.render(ipad).drawn == 1);
}

TEST_CASE("model scene: one that gets a much smaller file is drawn as before until the new mesh is on the device") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(box(20));
    CHECK(colour_at(b.draw(), 48, 32) == 'r');
    b.show_instead(id, box(5));
    b.w->step();
    REQUIRE(b.w->get<Bounds>(id)->max.x == 5);
    CHECK(b.frame().to_come);
    const Picture before = b.read();
    CHECK(colour_at(before, 32, 32) == 'r');
    CHECK(colour_at(before, 48, 32) == 'r');
    const Picture after = b.draw();
    CHECK(colour_at(after, 32, 32) == 'r');
    CHECK(colour_at(after, 48, 32) == '.');
}

TEST_CASE("model scene: no frame shows a new file's shape in the pictures of the one before") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(card(-28, kRedTexel, 8));
    b.draw();
    b.show_instead(id, card(4, kBlueTexel, kLargePicture));
    int frames = 0;
    for (std::string seen; seen != ".b" && frames < 10000; ++frames) {
        b.frame();
        const Picture p = b.read();
        seen = {colour_at(p, 16, 32), colour_at(p, 48, 32)};
        INFO("frame " << frames << " shows " << seen);
        REQUIRE((seen == "r." || seen == ".b"));
        b.w->step();
    }
    CHECK(frames > 1);
    CHECK(colour_at(b.draw(), 48, 32) == 'b');
}

TEST_CASE("model scene: an agent's look that reads other bytes in each step doesn't wait for the model's next pictures") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(card(-12, kRedTexel, 8));
    Description look = *get(*b.w, agents_look(*b.w));
    const auto from = [](Resource& r, const char* name, Kind kind, const char* type, const char* field, const char* view) {
        r = {};
        r.name = name;
        r.kind = kind;
        r.origin = Origin::World;
        r.world.source = Source::Payload;
        r.world.type = type;
        r.world.field = field;
        r.world.view = view;
    };
    from(look.resources[3], "color", Kind::Buffer, Reflect<modelstest::Paint>::name, "rgba", kBytesView);
    from(look.resources.emplace_back(), "pictures", Kind::Texture, Reflect<model::Model>::name, "pictures", kModelPicturesView);
    const auto paint = [&](Vec4 colour) {
        b.w->set(id, modelstest::Paint{b.w->payloads().put(&colour, sizeof(colour), b.w->step_number())});
        b.w->step();
    };
    b.w->set(id, RenderDescription{put(*b.w, look)});
    paint({1, 0, 0, 1});
    CHECK(colour_at(b.draw(), 32, 32) == 'r');
    b.show_instead(id, card(-12, kBlueTexel, kLargePicture));
    paint({0, 1, 0, 1});
    CHECK(b.frame().to_come);
    CHECK(colour_at(b.read(), 32, 32) == 'g');
}

TEST_CASE("model scene: one whose mesh can't be read says that its file can't be drawn, until it gets another") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    const Id id = b.show(card(-12, kRedTexel, 8));
    b.draw();
    const char nonsense[] = "no mesh";
    model::Model m = *b.w->get<model::Model>(id);
    m.mesh = b.w->payloads().put(nonsense, sizeof(nonsense), b.w->step_number());
    b.w->set(id, m);
    b.w->step();
    b.render();
    REQUIRE(b.w->has<RenderFailure>(id));
    CHECK(std::string(b.w->get<RenderFailure>(id)->why).starts_with("its file can't be drawn here: "));
    b.show_instead(id, card(-12, kBlueTexel, 8));
    CHECK_FALSE(b.w->has<RenderFailure>(id));
    CHECK(colour_at(b.draw(), 32, 32) == 'b');
}

TEST_CASE("model scene: one shows the area over its box until its mesh is on the device, and when that can't be read") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    b.renderer->set_scene(put(*b.w, scene_description(gpu::library_shader(*b.w, "scene_cull"), gpu::library_shader(*b.w, "scene"), b.renderer->scene().kinds())));
    b.render();
    const auto shows_area = [&](const Picture& p, uint32_t x, uint32_t y) {
        const Vec4 got = p.at(x, y), area = working_colour(kPlainLook);
        return std::abs(got.x - area.x) < 2e-3f && std::abs(got.y - area.y) < 2e-3f && std::abs(got.z - area.z) < 2e-3f && got.w > 0.99f;
    };
    const Id id = b.show(card(-12, kRedTexel, 8));
    b.frame();
    const Picture before = b.read();
    CHECK(shows_area(before, 32, 32));
    CHECK(shows_area(before, 22, 18));
    CHECK(colour_at(before, 10, 32) == '.');
    // Each frame has one of the two: an area that stayed would lie over the model.
    const auto enough = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (bool drawn = false; !drawn;) {
        b.w->step();
        const RenderResult now = b.frame();
        drawn = now.drawn;
        CHECK(now.drawn + now.scene_items == 1);
        const Picture p = b.read();
        CHECK((drawn ? colour_at(p, 32, 32) == 'r' : shows_area(p, 32, 32)));
        REQUIRE(std::chrono::steady_clock::now() < enough);
    }

    const char nonsense[] = "no mesh";
    model::Model m = *b.w->get<model::Model>(id);
    m.mesh = b.w->payloads().put(nonsense, sizeof(nonsense), b.w->step_number());
    b.w->set(id, m);
    b.w->step();
    b.render();
    CHECK(b.w->has<RenderFailure>(id));
    CHECK(shows_area(b.read(), 32, 32));
}

TEST_CASE("model scene: one draws over and under the others by its place in the order, and all share one depth texture") {
    Device* d = scene_device();
    if (!d) return;
    Board b(*d);
    // The first reaches far towards the viewer, and still lies under the second.
    const Id under = b.show(gltf::glb({gltf::rectangle({-10, -10}, {10, 10}, 100, gltf::colour(kRed))}), {24, 32, 0});
    b.show(gltf::glb({gltf::rectangle({-10, -10}, {10, 10}, -100, gltf::colour(kGreen))}), {40, 32, 0});
    const Picture p = b.draw("model-order");
    CHECK(colour_at(p, 16, 32) == 'r');
    CHECK(colour_at(p, 32, 32) == 'g');
    CHECK(colour_at(p, 48, 32) == 'g');
    CHECK(b.renderer->stats().pooled == 1);
    Placement front = *b.w->get<Placement>(under);
    front.layer = 1;
    b.w->set(under, front);
    b.w->step();
    CHECK(colour_at(b.draw(), 32, 32) == 'r');
}
