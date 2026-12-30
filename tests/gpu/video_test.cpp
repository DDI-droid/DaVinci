#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <span>
#include <thread>
#include <vector>

#include "assets.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/render/video_player.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "test_world.hpp"

// A video on the board as the scene draws it: plain, then as its picture, among other entities. The decoder here gives one colour a picture.
using namespace dv;
using namespace dv::render;
using namespace std::chrono_literals;

namespace {

constexpr uint32_t kSize = 128;
constexpr float kTolerance = 0.01f;
constexpr Vec4 kInk{1, 0, 0, 1}, kNothing{};

// The first picture is blue, those after it green.
struct Coloured final : DecodedPicture {
    explicit Coloured(bool f) : first(f) {}
    DeviceHandle texture(Device& d) const override {
        const DeviceHandle made = d.create_texture({1, 1, Format::RGBA8Srgb, kUseSampled});
        const uint8_t pixel[] = {0, uint8_t(first ? 0 : 255), uint8_t(first ? 255 : 0), 255};
        d.write_texture(made, std::as_bytes(std::span(pixel)));
        return made;
    }
    const bool first;
};

struct Colours final : PictureDecoder {
    Opened open(const video::File&, std::span<const std::byte>) override { return Opened::Yes; }
    std::shared_ptr<const DecodedPicture> decode(size_t picture, std::optional<uint32_t>) override { return std::make_shared<Coloured>(picture == 0); }
};

struct Board {
    explicit Board(Device& device) : d(device), r(*w, device, lib.order()) {
        root = lib.open();
        r.set_scene(put(*w, scene_description(gpu::library_shader(*w, "scene_cull"), gpu::library_shader(*w, "scene"), r.scene().kinds())));
        target = d.create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
        draw();
        load_all(*w);
    }
    ~Board() {
        d.destroy(target);
        const std::string problems = gpu::problems();
        INFO(problems);
        CHECK(problems.empty());
    }

    // 320 by 180 pixels at a fifth of that.
    Id video(Vec2 at) {
        const std::vector<std::byte> file = read_test_file("media/colours.mp4");
        REQUIRE(!file.empty());
        Placement p;
        p.pos = {at.x, at.y, 0};
        p.scale = {0.2f, 0.2f, 1};
        return video::create(*w, file.data(), file.size(), p, root);
    }
    Id stroke(Vec2 a, Vec2 b) {
        std::vector<ink::Sample> path;
        for (int i = 0; i <= 40; ++i) {
            ink::Sample s;
            s.x = a.x + (b.x - a.x) * float(i) / 40;
            s.y = a.y + (b.y - a.y) * float(i) / 40;
            s.t = float(i) * 8;
            path.push_back(s);
        }
        ink::Brush brush;
        brush.size = 8;
        brush.thinning = brush.streamline = 0;
        brush.color = kInk;
        return ink::create(*w, path, brush, {}, Placement{}, root);
    }
    void draw() {
        const ViewParams view{{kSize / 2.0, kSize / 2.0, 0}, 1, {float(kSize), float(kSize)}, 1};
        player.update(view);
        RenderOptions options;
        options.methods = 1u << uint32_t(RenderMethod::IPadNative);
        CHECK(r.render(view, target, kSize, kSize, options).failed == "");
        std::vector<std::byte> bytes;
        REQUIRE(d.read_texture(target, bytes));
        pixels.resize(bytes.size() / 2);
        for (size_t i = 0; i < pixels.size(); ++i) {
            uint16_t half = 0;
            std::memcpy(&half, bytes.data() + i * 2, 2);
            pixels[i] = from_half(half);
        }
    }
    bool is(uint32_t x, uint32_t y, Vec4 want) const {
        const float* got = &pixels[(size_t(y) * kSize + x) * 4];
        return std::abs(got[0] - want.x) < kTolerance && std::abs(got[1] - want.y) < kTolerance && std::abs(got[2] - want.z) < kTolerance && std::abs(got[3] - want.w) < kTolerance;
    }
    // Frames until the pixel has this colour, ten seconds at most.
    bool until(uint32_t x, uint32_t y, Vec4 want) {
        const auto end = std::chrono::steady_clock::now() + 10s;
        for (draw(); !is(x, y, want); draw()) {
            if (std::chrono::steady_clock::now() > end) return false;
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    std::unique_ptr<World> w = test_world(0, size_t(1) << 32);
    board::Library lib{*w};
    Id root;
    Device& d;
    Renderer r;
    bool may_decode = false;
    VideoPlayer player{*w, d, r.scene(), [this] { return may_decode ? std::make_unique<Colours>() : nullptr; }};
    DeviceHandle target = kNoHandle;
    std::vector<float> pixels;
};

// A texture's colours are the board's.
Vec4 texel(float r, float g, float b) { return {r, g, b, 1}; }

} // namespace

TEST_CASE("video look: it is a plain area until its first picture, which then lies in its place, under the ink that is over it") {
    if (!gpu::draws_scenes()) return;
    Board b(*gpu::device());
    b.stroke({0, 20}, {128, 20});
    const Id film = b.video({32, 10});
    b.stroke({0, 36}, {128, 36});
    b.w->step();
    const Vec4 red = working_colour(kInk), grey = working_colour(kPlainLook), blue = texel(0, 0, 1), green = texel(0, 1, 0);
    REQUIRE(b.until(60, 28, grey));
    gpu::exchange_image("video-plain", b.pixels, kSize);
    const auto among_ink = [&](Vec4 video) {
        CHECK(b.is(60, 20, video));
        CHECK(b.is(60, 36, red));
        CHECK(b.is(10, 20, red));
        CHECK(b.is(10, 28, kNothing));
        CHECK(b.is(100, 28, kNothing));
    };
    among_ink(grey);
    b.may_decode = true;
    REQUIRE(b.until(60, 28, blue));
    gpu::exchange_image("video-picture", b.pixels, kSize);
    among_ink(blue);

    video::seek(*b.w, film, 0.5);
    b.w->step();
    REQUIRE(b.until(60, 28, green));
    among_ink(green);

    // Moved and made bigger, it goes on over the edge of the screen.
    Placement p = *b.w->get<Placement>(film);
    p.pos = {64, 64, 0};
    p.scale = {0.4f, 0.4f, 1};
    b.w->set(film, p);
    b.w->step();
    b.draw();
    CHECK(b.is(60, 28, kNothing));
    CHECK(b.is(127, 127, green));
    CHECK(b.is(66, 66, green));
}
