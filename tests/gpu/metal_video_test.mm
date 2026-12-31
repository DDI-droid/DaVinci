#include <doctest/doctest.h>

#import <Metal/Metal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "apple/metal_device.hpp"
#include "apple/surface_gpu.hpp"
#include "apple/video_pictures.hpp"
#include "assets.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/video_file.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/renderer.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "slow_files.hpp"
#include "test_world.hpp"

// Videos from their files to the pixels of a frame, by VideoToolbox and Metal as on an iPad.
using namespace dv;
using namespace dv::render;
using namespace std::chrono_literals;

namespace {

using Bytes = std::vector<std::byte>;
using Clock = std::chrono::steady_clock;

// What compression, 8 bits and Y'CbCr take from a colour, in linear light.
constexpr float kTolerance = 0.03f;
constexpr const char* kBench = "DV_VIDEO_BENCH";

MetalDevice* metal_device() { return gpu::draws_scenes() ? dynamic_cast<MetalDevice*>(gpu::device()) : nullptr; }

Bytes media(const std::string& name) {
    Bytes out = read_test_file(("media/" + name).c_str());
    REQUIRE(!out.empty());
    return out;
}

struct Pixels {
    uint32_t width = 0;
    std::vector<float> rgba;
    Vec4 at(uint32_t x, uint32_t y) const {
        const float* p = &rgba[(size_t(y) * width + x) * 4];
        return {p[0], p[1], p[2], p[3]};
    }
};

bool alike(Vec4 a, Vec4 b, float tolerance = kTolerance) {
    return std::abs(a.x - b.x) < tolerance && std::abs(a.y - b.y) < tolerance && std::abs(a.z - b.z) < tolerance && std::abs(a.w - b.w) < tolerance;
}

std::string rgba(Vec4 c) {
    char out[96];
    std::snprintf(out, sizeof(out), "%.3f %.3f %.3f %.3f", double(c.x), double(c.y), double(c.z), double(c.w));
    return out;
}

// An iPad's board, seen at one pixel for each point.
struct Ipad {
    Ipad(MetalDevice& device, uint32_t w_px, uint32_t h_px) : width(w_px), height(h_px), d(device), r(*w, device, lib.order()) {
        root = lib.open();
        r.set_scene(put(*w, scene_description(gpu::library_shader(*w, "scene_cull"), gpu::library_shader(*w, "scene"), r.scene().kinds())));
        gpu = open_surface_gpu(d.native_device(), *w, gpu::library_shader(*w, "video"));
        REQUIRE(gpu);
        target = d.create_texture({width, height, kWorkingFormat, kUseAttachment | kUseSampled});
        draw();
        load_all(*w);
    }
    ~Ipad() {
        d.destroy(target);
        const std::string problems = gpu::problems();
        INFO(problems);
        CHECK(problems.empty());
    }

    Id video(const Bytes& file, Vec2 at = {}, float scale = 1) {
        Placement p;
        p.pos = {at.x, at.y, 0};
        p.scale = {scale, scale, 1};
        const Id id = video::create(*w, file.data(), file.size(), p, root);
        w->step();
        return id;
    }
    RenderResult render() {
        player.update(view);
        RenderOptions options;
        options.methods = 1u << uint32_t(RenderMethod::IPadNative);
        return r.render(view, target, width, height, options);
    }
    const Pixels& draw() {
        CHECK(render().failed == "");
        Bytes bytes;
        REQUIRE(d.read_texture(target, bytes));
        pixels.width = width;
        pixels.rgba.resize(bytes.size() / 2);
        for (size_t i = 0; i < pixels.rgba.size(); ++i) {
            uint16_t half = 0;
            std::memcpy(&half, bytes.data() + i * 2, 2);
            pixels.rgba[i] = from_half(half);
        }
        return pixels;
    }
    // Frames until this pixel has the colour, ten seconds at most.
    bool until(uint32_t x, uint32_t y, Vec4 want, float tolerance = kTolerance) {
        const auto end = Clock::now() + 10s;
        while (!alike(draw().at(x, y), want, tolerance)) {
            if (Clock::now() > end) return false;
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }
    std::string why(Id id) const {
        const RenderFailure* f = w->get<RenderFailure>(id);
        return f ? f->why : "";
    }

    const uint32_t width, height;
    std::unique_ptr<World> w = test_world(0, size_t(1) << 32);
    board::Library lib{*w};
    Id root;
    MetalDevice& d;
    Renderer r;
    std::shared_ptr<SurfaceGpu> gpu;
    VideoPlayer player{*w, d, r.scene(), [this] { return video_pictures(gpu); }};
    ViewParams view{{width / 2.0, height / 2.0, 0}, 1, {float(width), float(height)}, 1};
    DeviceHandle target = kNoHandle;
    Pixels pixels;
};

// The colours of the files in tests/media, a tenth of a second each, as ffmpeg names them.
const Vec4 kColours[] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 0, 1}, {1, 0, 1, 1}, {0, 1, 1, 1}, {1, 1, 1, 1}, {128 / 255.f, 128 / 255.f, 128 / 255.f, 1}, {1, 165 / 255.f, 0, 1}, {0, 0, 0, 1}};

size_t inside(const Bytes& file, std::string_view box) {
    const auto same = [](std::byte a, char b) { return a == std::byte(b); };
    const auto at = std::search(file.begin(), file.end(), box.begin(), box.end(), same);
    REQUIRE(at != file.end());
    return size_t(at - file.begin()) + box.size();
}

// The file with a track that is turned so many quarters clockwise.
Bytes turned(Bytes file, uint32_t turns) {
    const int cells[4][4] = {{1, 0, 0, 1}, {0, 1, -1, 0}, {-1, 0, 0, -1}, {0, -1, 1, 0}};
    const size_t matrix = inside(file, "tkhd") + 40;
    const size_t places[] = {0, 4, 12, 16};
    for (size_t i = 0; i < 4; ++i)
        for (size_t k = 0; k < 4; ++k) file[matrix + places[i] + k] = std::byte(uint32_t(cells[turns][i] << 16) >> (24 - 8 * k));
    return file;
}

} // namespace

TEST_CASE("metal video: each second of a file has its colours, whichever codec and device wrote it") {
    MetalDevice* d = metal_device();
    if (!d) return;
    for (const char* name : {"colours.mp4", "colours-hevc.mp4", "phone.mov"}) {
        INFO(name);
        Ipad s(*d, 320, 320);
        const Id id = s.video(media(name));
        for (size_t i = 0; i < std::size(kColours); ++i) {
            video::seek(*s.w, id, 0.1 * double(i) + 0.05);
            s.w->step();
            const Vec4 want = working_colour(kColours[i]);
            const bool good = s.until(90, 90, want);
            INFO("colour " << i << " is " << rgba(s.pixels.at(90, 90)) << " and not " << rgba(want) << "; " << s.why(id));
            REQUIRE(good);
        }
        CHECK(s.why(id).empty());
        // It plays through, and round again.
        video::seek(*s.w, id, 0);
        video::loop(*s.w, id, true);
        video::play(*s.w, id, true);
        for (int i = 0; i < 70; ++i) {
            const Vec4 want = working_colour(kColours[size_t(video::position(*s.w, id) * 10 + 1e-6) % 10]);
            if (!s.until(90, 90, want)) FAIL("step " << i << " shows " << rgba(s.pixels.at(90, 90)) << " and not " << rgba(want));
            s.w->step();
        }
    }
}

TEST_CASE("metal video: a file's colours are those it was made with, by BT.601 and BT.2020 too, in full range, and when it names nothing") {
    MetalDevice* d = metal_device();
    if (!d) return;
    for (const char* name : {"bt601.mp4", "full-range.mp4", "unnamed-180.mp4", "unnamed-720.mp4", "bt2020.mp4"}) {
        INFO(name);
        Ipad s(*d, 320, 320);
        const Id id = s.video(media(name));
        for (size_t i = 0; i < std::size(kColours); ++i) {
            video::seek(*s.w, id, 0.1 * double(i) + 0.05);
            s.w->step();
            const Vec4 want = working_colour(kColours[i]);
            const bool good = s.until(90, 90, want);
            INFO("colour " << i << " is " << rgba(s.pixels.at(90, 90)) << " and not " << rgba(want) << "; " << s.why(id));
            CHECK(good);
        }
    }
}

TEST_CASE("metal video: a file whose camera was held any way stands upright") {
    MetalDevice* d = metal_device();
    if (!d) return;
    // Clockwise from the top left corner.
    const Vec4 corners[] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {1, 1, 1, 1}, {0, 0, 1, 1}};
    const Bytes file = media("corners.mp4");
    for (uint32_t turns = 0; turns < 4; ++turns) {
        INFO(turns << " quarter turns");
        Ipad s(*d, 320, 320);
        const Id id = s.video(turned(file, turns));
        const uint32_t right = turns % 2 ? 160 : 300, low = turns % 2 ? 300 : 160;
        const std::pair<uint32_t, uint32_t> at[] = {{20, 20}, {right, 20}, {right, low}, {20, low}};
        CHECK(s.until(20, 20, working_colour(corners[(4 - turns) % 4])));
        for (uint32_t i = 0; i < 4; ++i) {
            const Vec4 want = working_colour(corners[(i + 4 - turns) % 4]), got = s.pixels.at(at[i].first, at[i].second);
            INFO("corner " << i << " is " << rgba(got) << " and not " << rgba(want) << "; " << s.why(id));
            CHECK(alike(got, want));
        }
    }
}

// Of every four of the file's pixels in a row one is white, which only their mean shows at a quarter.
TEST_CASE("metal video: shown small, each pixel is the mean light of those it stands for, held any way") {
    MetalDevice* d = metal_device();
    if (!d) return;
    const Bytes file = media("columns.mp4");
    for (uint32_t turns = 0; turns < 4; ++turns) {
        INFO(turns << " quarter turns");
        Ipad s(*d, 80, 80);
        const Id id = s.video(turned(file, turns), {}, 0.25f);
        CHECK(s.until(20, 20, {0.25f, 0.25f, 0.25f, 1}));
        const uint32_t right = turns % 2 ? 44 : 79, low = turns % 2 ? 79 : 44;
        for (const auto& [x, y] : {std::pair{1u, 1u}, {right - 1, 1u}, {right - 1, low - 1}, {1u, low - 1}}) {
            INFO("at " << x << ", " << y << " it is " << rgba(s.pixels.at(x, y)) << "; " << s.why(id));
            CHECK(alike(s.pixels.at(x, y), {0.25f, 0.25f, 0.25f, 1}));
        }
    }
}

// No other builds on the damaged one, whose first unit says that it is far longer than the picture.
TEST_CASE("metal video: a file with a damaged picture plays on right after it") {
    MetalDevice* d = metal_device();
    if (!d) return;
    Bytes bytes = media("colours.mp4");
    std::string problem;
    const auto file = video::read({bytes.data(), bytes.size()}, problem);
    REQUIRE(file);
    std::fill_n(bytes.begin() + std::ptrdiff_t(file->pictures[file->in_time[7]].at), file->length_bytes, std::byte(0xff));
    Ipad s(*d, 320, 180);
    const Id id = s.video(bytes);
    video::play(*s.w, id, true);
    for (int i = 0; i < 59; ++i) {
        const Vec4 want = working_colour(kColours[size_t(video::position(*s.w, id) * 10 + 1e-6)]);
        if (!s.until(90, 90, want)) FAIL("step " << i << " shows " << rgba(s.pixels.at(90, 90)) << " and not " << rgba(want));
        // Two steps show one picture. A slow machine too gets the time to give the damaged one up.
        for (const auto end = Clock::now() + 1s; i == 14 && Clock::now() < end;) s.draw();
        s.w->step();
    }
    CHECK(s.why(id).empty());
}

// Above sixteen greys, from none of the film's signal to all of it; below white, half grey, red, lime, blue, yellow, magenta and cyan, of which white has 203 nits.
TEST_CASE("metal video: a film in HDR shows in the board's light, with white as white and no grey darker than the one before") {
    MetalDevice* d = metal_device();
    if (!d) return;
    // In sRGB's 8 bits, calculated apart from the shader by the same reports of the ITU.
    const std::pair<const char*, std::array<Vec4, 8>> films[] = {
        {"hlg.mp4", {{{229, 229, 229}, {128, 128, 128}, {231, 47, 25}, {80, 230, 54}, {44, 18, 205}, {229, 229, 57}, {226, 49, 222}, {79, 228, 228}}}},
        {"pq.mp4", {{{229, 229, 229}, {128, 128, 128}, {249, 0, 0}, {11, 233, 0}, {0, 0, 235}, {229, 230, 0}, {234, 1, 235}, {0, 230, 230}}}},
    };
    for (const auto& film : films) {
        INFO(film.first);
        Ipad s(*d, 320, 180);
        const Id id = s.video(media(film.first));
        const auto want = [&](size_t i) { return working_colour({film.second[i].x / 255, film.second[i].y / 255, film.second[i].z / 255, 1}); };
        const bool white = s.until(20, 135, want(0));
        INFO("white is " << rgba(s.pixels.at(20, 135)) << "; " << s.why(id));
        REQUIRE(white);
        for (uint32_t i = 1; i < film.second.size(); ++i) {
            const Vec4 got = s.pixels.at(20 + 40 * i, 135);
            INFO("colour " << i << " is " << rgba(got) << " and not " << rgba(want(i)));
            CHECK(alike(got, want(i)));
        }
        const bool all_apart = std::string_view(film.first) == "hlg.mp4";
        // BT.2100 and BT.2390 at signals 0, 8/15 and 1 give HLG 0/148/255 and PQ 0/203/255 in sRGB's 8 bits.
        const int expected[] = {0, all_apart ? 148 : 203, 255};
        for (uint32_t i = 0; i < 3; ++i) {
            const float value = float(expected[i]) / 255;
            CHECK(alike(s.pixels.at(10 + 20 * (i == 0 ? 0 : i == 1 ? 8 : 15), 45), working_colour({value, value, value, 1}), 0.015f));
        }
        for (uint32_t i = 0; i < 16; ++i) {
            const Vec4 grey = s.pixels.at(10 + 20 * i, 45), before = i ? s.pixels.at(20 * i - 10, 45) : Vec4{-1, -1, -1, 1};
            INFO("grey " << i << " is " << rgba(grey) << " after " << rgba(before));
            CHECK((all_apart ? grey.y > before.y : grey.y >= before.y));
            CHECK(alike(grey, {grey.y, grey.y, grey.y, 1}, 0.01f));
        }
    }
}

namespace {

// What video.slang makes of a stream's limited-range Y'CbCr by BT.601's matrix, in sRGB as the texture stores it.
std::vector<uint8_t> streamed(double y, double cb, double cr, double a) {
    const auto light = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
    const auto stored = [&](double v) { return uint8_t(std::lround(255 * (v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055))); };
    const double luma = (y - 16) / 219, r = luma + 2 * (1 - 0.299) * (cr - 128) / 224, b = luma + 2 * (1 - 0.114) * (cb - 128) / 224;
    const double g = (luma - 0.299 * r - 0.114 * b) / (1 - 0.299 - 0.114);
    std::vector<uint8_t> out;
    for (const double c : {r, g, b}) out.push_back(stored(std::min(light(std::clamp(c, 0.0, 1.0)), a / 255)));
    out.push_back(uint8_t(a));
    return out;
}

Retained<CVPixelBufferRef> planes_of(uint32_t side, bool alpha) {
    NSDictionary* how = @{(__bridge NSString*)kCVPixelBufferMetalCompatibilityKey: @YES, (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVPixelBufferRef made = nullptr;
    CVPixelBufferCreate(nullptr, side, side, alpha ? kCVPixelFormatType_420YpCbCr8VideoRange_8A_TriPlanar : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                        (__bridge CFDictionaryRef)how, &made);
    return Retained<CVPixelBufferRef>(made);
}

} // namespace

// Colours that go up along the rows and down the columns; those of each 2 by 2 pixels are alike, as the video stores them.
TEST_CASE("metal video: a stream's picture keeps the pixels it always had, with alpha and without") {
    MetalDevice* d = metal_device();
    if (!d) return;
    constexpr uint32_t kSide = 64;
    const auto w = test_world(0, size_t(1) << 30);
    const std::shared_ptr<SurfaceGpu> gpu = open_surface_gpu(d->native_device(), *w, gpu::library_shader(*w, "video"));
    REQUIRE(gpu);
    for (const bool alpha : {false, true}) {
        INFO("alpha " << alpha);
        const auto y_at = [](uint32_t, uint32_t y) { return uint8_t(16 + 3 * y); };
        constexpr uint8_t kCb = 90, kCr = 160;
        const auto a_at = [&](uint32_t x) { return uint8_t(alpha ? x * 4 : 255); };
        const Retained<CVPixelBufferRef> picture = planes_of(kSide, alpha);
        REQUIRE(picture);
        CVPixelBufferLockBaseAddress(picture.get(), 0);
        for (size_t plane = 0; plane < (alpha ? 3 : 2); ++plane) {
            auto* bytes = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(picture.get(), plane));
            const size_t row = CVPixelBufferGetBytesPerRowOfPlane(picture.get(), plane), rows = CVPixelBufferGetHeightOfPlane(picture.get(), plane);
            for (size_t y = 0; y < rows; ++y)
                for (size_t x = 0; x < kSide; ++x) bytes[y * row + x] = plane == 0 ? y_at(uint32_t(x), uint32_t(y)) : plane == 2 ? a_at(uint32_t(x)) : x % 2 ? kCr : kCb;
        }
        CVPixelBufferUnlockBaseAddress(picture.get(), 0);
        id<MTLTexture> into = [&] {
            MTLTextureDescriptor* t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB width:kSide height:kSide mipmapped:NO];
            t.usage = MTLTextureUsageRenderTarget;
            t.storageMode = MTLStorageModePrivate;
            return [gpu->device newTextureWithDescriptor:t];
        }();
        id<MTLBuffer> out = [gpu->device newBufferWithLength:kSide * kSide * 4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [gpu->queue commandBuffer];
        Planes planes(gpu->device);
        const SquareData whole{0, 0, kSide, kSide};
        REQUIRE(gpu->draw(commands, into, picture.get(), alpha, {&whole, 1}, planes));
        id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
        [copy copyFromTexture:into sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kSide, kSide, 1) toBuffer:out destinationOffset:0
            destinationBytesPerRow:kSide * 4 destinationBytesPerImage:kSide * kSide * 4];
        [copy endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        const auto* got = static_cast<const uint8_t*>(out.contents);
        int most = 0;
        for (uint32_t y = 0; y < kSide; ++y)
            for (uint32_t x = 0; x < kSide; ++x) {
                const std::vector<uint8_t> want = streamed(y_at(x, y), kCb, kCr, a_at(x));
                for (size_t c = 0; c < 4; ++c) most = std::max(most, std::abs(int(got[(y * kSide + x) * 4 + c]) - int(want[c])));
            }
        CHECK(most <= 1);
        // To the byte as they were on this GPU before files had videos too; another kind of GPU may round one otherwise.
        const Hash128 before = alpha ? Hash128{0x5b1e0ea2bc4f3732, 0xfabd57eb7df54167} : Hash128{0x93fbae25d3cb77d8, 0xb094a487591d9b86};
        CHECK(content_hash(got, kSide * kSide * 4) == before);
    }
}

namespace {

double percentile(std::vector<double> all, double part) {
    std::ranges::sort(all);
    return all[size_t(part * double(all.size() - 1))];
}

double ms_since(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }

void show_now(Ipad& s) { s.r.scene().show_at(std::chrono::duration<double>(Clock::now().time_since_epoch()).count()); }

// Handed to the GPU as the app does, and not waited for.
void send(Ipad& s) {
    gpu::draw_and_go_on([&] {
        RenderOptions options;
        options.methods = 1u << uint32_t(RenderMethod::IPadNative);
        s.r.render(s.view, s.target, s.width, s.height, options);
    });
}

// How long a frame takes until the GPU has drawn it.
double drawn_ms(Ipad& s) {
    std::vector<double> all;
    const auto began = Clock::now();
    for (int i = 0; i < 120; ++i) {
        std::this_thread::sleep_until(began + i * 1s / 60.0);
        s.w->step();
        show_now(s);
        const auto start = Clock::now();
        s.render();
        all.push_back(ms_since(start));
    }
    return percentile(all, 0.5);
}

// Frames at 120 a second with a step for every second of them.
void measure(Ipad& s, const char* what, int frames) {
    std::vector<double> player_ms, frame_ms;
    std::map<uint64_t, DeviceHandle> shown;
    int pictures = 0;
    const auto began = Clock::now();
    int left_out = 0;
    for (int i = 0; i < frames; ++i) {
        std::this_thread::sleep_until(began + i * 1s / 120.0);
        if (i % 2 == 0) s.w->step();
        if (s.d.busy(4ms)) {
            ++left_out;
            continue;
        }
        show_now(s);
        const double start = thread_ran_ms();
        s.player.update(s.view);
        const double updated = thread_ran_ms();
        send(s);
        player_ms.push_back(updated - start);
        frame_ms.push_back(thread_ran_ms() - start);
        s.w->query<const video::Video>().each([&](Id id, const video::Video&) {
            const NodePicture* p = s.r.scene().picture(id);
            if (p && std::exchange(shown[id.v], p->texture) != p->texture) ++pictures;
        });
    }
    s.d.submit(nullptr);
    const double seconds = std::chrono::duration<double>(Clock::now() - began).count();
    std::printf("%-28s player %.3f ms (p95 %.3f, most %.3f)  whole frame %.3f ms (p95 %.3f, most %.3f)  drawn after %.1f ms  %.1f new pictures a second, %d of %d frames left out\n", what,
                percentile(player_ms, 0.5), percentile(player_ms, 0.95), percentile(player_ms, 1), percentile(frame_ms, 0.5), percentile(frame_ms, 0.95), percentile(frame_ms, 1),
                drawn_ms(s), pictures / seconds, left_out, frames);
}

} // namespace

TEST_CASE("metal video bench: a frame's own work on the CPU with a video that plays, is paused or is out of view" * doctest::skip(!std::getenv(kBench))) {
    MetalDevice* d = metal_device();
    if (!d) return;
    const Bytes file = read_file(std::getenv(kBench));
    REQUIRE(!file.empty());
    Ipad s(*d, 2732, 2048);
    // Something is drawn in every one of them.
    const Id still = s.video(media("colours.mp4"), {100, 100});
    REQUIRE(s.until(200, 200, working_colour(kColours[0])));
    const Id id = s.video(file, {400, 400});
    video::loop(*s.w, id, true);
    const auto stand = [&](bool plays, double x) {
        video::play(*s.w, id, plays);
        s.w->set(id, Placement{{x, 400, 0}});
        s.w->step();
        for (int i = 0; i < 60; ++i) s.draw();
        std::this_thread::sleep_for(4s);
    };
    for (int round = 0; round < 2; ++round) {
        s.w->set(id, RenderOn{RenderMethod::None});
        stand(false, 400);
        measure(s, "none but a still one", 600);
        s.w->set(id, RenderOn{RenderMethod::IPadNative});
        stand(false, 400);
        measure(s, "and one that is paused", 600);
        stand(true, 50000);
        CHECK(s.player.decoding() == 0);
        measure(s, "and one out of view", 600);
        stand(true, 400);
        measure(s, "and one that plays", 1200);
    }
    // Across the video, from its left side to its right.
    for (int k = 0; k < 300; ++k) {
        std::vector<ink::Sample> path(41);
        for (int i = 0; i <= 40; ++i) {
            path[size_t(i)].x = 420 + 47 * float(i);
            path[size_t(i)].y = 420 + 3.4f * float(k) + 12 * std::sin(float(i) / 3);
            path[size_t(i)].t = float(i) * 8;
        }
        ink::Brush brush;
        brush.size = 6;
        ink::create(*s.w, path, brush, {}, Placement{}, s.root);
    }
    for (int round = 0; round < 2; ++round) {
        s.w->set(id, RenderOn{RenderMethod::None});
        stand(false, 400);
        measure(s, "300 strokes, no video", 600);
        s.w->set(id, RenderOn{RenderMethod::IPadNative});
        stand(true, 400);
        measure(s, "300 strokes over one", 1200);
    }
    CHECK(s.w->alive(still));
}

TEST_CASE("metal video bench: from play until a video moves that was paused for long, near its key picture and far from it" * doctest::skip(!std::getenv(kBench))) {
    MetalDevice* d = metal_device();
    if (!d) return;
    const Bytes bytes = read_file(std::getenv(kBench));
    std::string problem;
    const std::optional<video::File> file = video::read({bytes.data(), bytes.size()}, problem);
    REQUIRE(file);
    Ipad s(*d, 2732, 2048);
    const Id id = s.video(bytes, {400, 400});
    const auto shown = [&] { return s.r.scene().picture(id) ? s.r.scene().picture(id)->texture : kNoHandle; };
    const auto frames = [&](std::chrono::milliseconds time, auto&& each) {
        const auto began = Clock::now();
        for (int i = 0; Clock::now() < began + time; ++i) {
            std::this_thread::sleep_until(began + i * 1s / 120.0);
            if (i % 2 == 0) s.w->step();
            if (s.d.busy(4ms)) continue;
            show_now(s);
            s.player.update(s.view);
            send(s);
            each();
        }
    };
    for (const double at : {4.05, 5.0, 5.95}) {
        const size_t picture = file->shown_at(at);
        for (const auto pause : {1000ms, 4500ms}) {
            video::play(*s.w, id, false);
            video::seek(*s.w, id, at);
            frames(pause, [] {});
            const bool open = s.player.decoding() != 0;
            DeviceHandle last = shown();
            REQUIRE(last);
            video::play(*s.w, id, true);
            const auto pressed = Clock::now();
            double moves = 0;
            int pictures = 0;
            frames(2000ms, [&] {
                if (shown() == std::exchange(last, shown())) return;
                if (!moves) moves = ms_since(pressed);
                ++pictures;
            });
            std::printf("play, %3zu pictures after the key picture, decoder %-6s moves after %.0f ms, then %.1f new pictures a second\n", picture - file->start_for(picture),
                        open ? "open" : "closed", moves, pictures * 1000.0 / (2000 - moves));
            CHECK(moves > 0);
        }
    }
    s.d.submit(nullptr);
}
