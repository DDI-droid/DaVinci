#include <doctest/doctest.h>

#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "apple/metal_device.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/renderer.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "test_world.hpp"

// Frames handed to the GPU as the iPad does: the CPU goes on, and what the GPU still reads stays as it was.
using namespace dv;
using namespace dv::render;

namespace {

constexpr uint32_t kSide = 4;
constexpr uint32_t kThreads = 64;
constexpr double kSlowMs = 200;
// What the CPU's own work stays well under, and a wait for a slow frame well over.
constexpr double kWaitMs = kSlowMs / 4;
// Less than a slow frame has left at its start, and more than any does.
constexpr std::chrono::milliseconds kFar{100}, kNear{60000};
constexpr uint32_t kTriedTurns = 1u << 21;
constexpr double kMostTurns = 1u << 30;
constexpr uint64_t kBytes = kThreads * sizeof(Vec4);
constexpr Vec4 kRed{1, 0, 0, 1}, kGreen{0, 1, 0, 1}, kBlue{0, 0, 1, 1};

// The copy's index hangs on its whole loop, so it reads the buffer only at the end; the fragments wait for the copy.
constexpr const char* kSource = R"(#include <metal_stdlib>
using namespace metal;
kernel void slow_copy(device const float4* from [[buffer(0)]], device float4* to [[buffer(1)]], device const uint* turns [[buffer(2)]],
                      uint i [[thread_position_in_grid]]) {
    uint x = i + 1;
    for (uint n = turns[0]; n > 0; --n) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
    }
    to[i] = from[x == 0 ? 0 : i];
}
vertex float4 cover_vertex(uint id [[vertex_id]]) {
    float2 corner = float2((id << 1) & 2, id & 2);
    return float4(corner * 2.0 - 1.0, 0.0, 1.0);
}
fragment float4 colour_fragment(device const float4* copied [[buffer(0)]], device const float4* colour [[buffer(1)]]) {
    return min(copied[0], colour[0]);
}
fragment float4 image_fragment(device const float4* copied [[buffer(0)]], texture2d<float> image [[texture(0)]]) {
    return image.read(uint2(0, 0)) * copied[0].w;
}
)";

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

// CI's Mac can sleep twice as long as it was asked to.
void work_until(Clock::time_point then) {
    while (Clock::now() < then) {}
}

MetalDevice* metal_device() { return dynamic_cast<MetalDevice*>(gpu::device()); }

std::vector<std::byte> filled(Vec4 colour, size_t values = kThreads) {
    const std::vector<Vec4> all(values, colour);
    const auto bytes = std::as_bytes(std::span(all));
    return {bytes.begin(), bytes.end()};
}

// This file's shaders, and a copy that takes the GPU at least kSlowMs.
class Frames {
public:
    explicit Frames(MetalDevice& d) : d_(d) {
        shader_.entries = {{"slow_copy", Stage::Compute, {kThreads, 1, 1}, {}}, {"cover_vertex", Stage::Vertex, {1, 1, 1}, {}},
                           {"colour_fragment", Stage::Fragment, {1, 1, 1}, {}}, {"image_fragment", Stage::Fragment, {1, 1, 1}, {}}};
        shader_.params = {{"from", ParamKind::Storage, 0, 0, 0},   {"to", ParamKind::StorageRW, 0, 1, 1}, {"turns", ParamKind::Storage, 0, 2, 2},
                          {"copied", ParamKind::Storage, 0, 3, 0}, {"colour", ParamKind::Storage, 0, 4, 1}, {"image", ParamKind::Texture, 0, 5, 0}};
        copy_ = compute();
        colour_ = fill("colour_fragment");
        image_ = fill("image_fragment");
        turns_ = d_.create_buffer({sizeof(uint32_t), kUseStorage | kUseUpload});
        const DeviceHandle from = d_.create_buffer({kBytes, kUseStorage}), to = d_.create_buffer({kBytes, kUseStorage});
        const auto timed = [&](uint32_t turns) {
            d_.write_buffer(turns_, 0, std::as_bytes(std::span(&turns, 1)));
            const auto began = Clock::now();
            copy(from, to);
            REQUIRE(d_.submit(nullptr));
            return ms_since(began);
        };
        // The GPU of CI's Mac is slower for a while now and then, so the quickest try says how much work is enough.
        double quickest = timed(kTriedTurns);
        for (int i = 0; i < 4; ++i) quickest = std::min(quickest, timed(kTriedTurns));
        REQUIRE(timed(uint32_t(std::min(kTriedTurns * 1.6 * kSlowMs / quickest, kMostTurns))) >= kSlowMs);
        d_.destroy(from);
        d_.destroy(to);
    }
    ~Frames() {
        for (DeviceHandle h : {copy_, colour_, image_, turns_}) d_.destroy(h);
    }
    Frames(const Frames&) = delete;
    Frames& operator=(const Frames&) = delete;

    void copy(DeviceHandle from, DeviceHandle to) {
        Call c;
        c.action = Action::Dispatch;
        c.pipeline = copy_;
        c.bindings = {{param("from"), from, 0, kBytes}, {param("to"), to, 0, kBytes}, {param("turns"), turns_, 0, sizeof(uint32_t)}};
        c.counts[0] = 1;
        d_.execute(c);
    }
    // Fills the target with the colour, once the copy is there.
    void draw_colour(DeviceHandle copied, DeviceHandle colour, DeviceHandle target) {
        cover(colour_, {{param("copied"), copied, 0, kBytes}, {param("colour"), colour, 0, kBytes}}, target);
    }
    void draw_image(DeviceHandle copied, DeviceHandle image, DeviceHandle target) {
        cover(image_, {{param("copied"), copied, 0, kBytes}, {param("image"), image, 0, 0}}, target);
    }

private:
    const Param* param(std::string_view name) const { return find_param(shader_, name); }
    std::span<const std::byte> code() const { return std::as_bytes(std::span(source_)); }

    DeviceHandle made(const Pipeline& state, std::vector<StageCode> stages, std::vector<Format> colors) {
        std::string error;
        const DeviceHandle pipe = d_.create_pipeline({&shader_, std::move(stages), &state, std::move(colors), false}, &error);
        REQUIRE_MESSAGE(pipe, error);
        return pipe;
    }
    DeviceHandle compute() {
        Pipeline state;
        state.compute = "slow_copy";
        return made(state, {{Stage::Compute, state.compute, code()}}, {});
    }
    DeviceHandle fill(const char* fragment) {
        Pipeline state;
        state.vertex = "cover_vertex";
        state.fragment = fragment;
        state.blend = Blend::Replace;
        return made(state, {{Stage::Vertex, state.vertex, code()}, {Stage::Fragment, state.fragment, code()}}, {kWorkingFormat});
    }
    void cover(DeviceHandle pipe, std::vector<Binding> bindings, DeviceHandle target) {
        RenderPassInfo pass;
        pass.colors = {{target, Load::Clear, {}}};
        pass.width = pass.height = kSide;
        Call c;
        c.pipeline = pipe;
        c.bindings = std::move(bindings);
        c.counts[0] = 3;
        d_.begin_render_pass(pass);
        d_.execute(c);
        d_.end_render_pass();
    }

    MetalDevice& d_;
    std::string source_ = kSource;
    Shader shader_;
    DeviceHandle copy_ = kNoHandle, colour_ = kNoHandle, image_ = kNoHandle, turns_ = kNoHandle;
};

DeviceHandle new_target(MetalDevice& d) { return d.create_texture({kSide, kSide, kWorkingFormat, kUseAttachment}); }

void check_shows(MetalDevice& d, DeviceHandle target, Vec4 colour) {
    std::vector<std::byte> pixels;
    REQUIRE(d.read_texture(target, pixels));
    const uint16_t want[4] = {to_half(colour.x), to_half(colour.y), to_half(colour.z), to_half(colour.w)};
    REQUIRE(pixels.size() == size_t(kSide) * kSide * sizeof(want));
    for (size_t at = 0; at < pixels.size(); at += sizeof(want)) {
        uint16_t got[4];
        std::memcpy(got, pixels.data() + at, sizeof(got));
        INFO("pixel " << at / sizeof(want) << " is " << from_half(got[0]) << " " << from_half(got[1]) << " " << from_half(got[2]) << " " << from_half(got[3]));
        CHECK(std::memcmp(got, want, sizeof(want)) == 0);
    }
}

void check_clean() {
    const std::string p = gpu::problems();
    INFO(p);
    CHECK(p.empty());
}

constexpr const char* kReason = "the GPU gave up";

// While it lives, Metal says of every command buffer the GPU is done with that it failed: CI's GPU reports no failure of its own.
class FailingGpu {
public:
    explicit FailingGpu(id<MTLDevice> gpu) {
        const Class type = object_getClass([[gpu newCommandQueue] commandBuffer]);
        status_ = class_getInstanceMethod(type, @selector(status));
        error_ = class_getInstanceMethod(type, @selector(error));
        const auto real = reinterpret_cast<MTLCommandBufferStatus (*)(id, SEL)>(method_getImplementation(status_));
        real_status_ = method_setImplementation(status_, imp_implementationWithBlock(^MTLCommandBufferStatus(id buffer) {
            const MTLCommandBufferStatus status = real(buffer, @selector(status));
            return status == MTLCommandBufferStatusCompleted ? MTLCommandBufferStatusError : status;
        }));
        real_error_ = method_setImplementation(error_, imp_implementationWithBlock(^NSError*(id) {
            return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:1 userInfo:@{NSLocalizedDescriptionKey : @(kReason)}];
        }));
    }
    ~FailingGpu() {
        imp_removeBlock(method_setImplementation(status_, real_status_));
        imp_removeBlock(method_setImplementation(error_, real_error_));
    }
    FailingGpu(const FailingGpu&) = delete;
    FailingGpu& operator=(const FailingGpu&) = delete;

private:
    Method status_, error_;
    IMP real_status_, real_error_;
};

constexpr uint32_t kBoardSide = 256;

// An image file of one colour, in the plainest format there is.
std::vector<std::byte> image_file(uint32_t side) {
    const std::string head = "P6\n" + std::to_string(side) + " " + std::to_string(side) + "\n255\n";
    std::vector<std::byte> out(head.size() + size_t(side) * side * 3, std::byte{200});
    std::memcpy(out.data(), head.data(), head.size());
    return out;
}

Id line(World& w, Id parent, float y) {
    std::vector<ink::Sample> pen;
    for (int i = 0; i <= 100; ++i) pen.push_back({20 + 2 * float(i), y, 0.5f, float(i) * 4});
    return ink::create(w, pen, {}, {}, Placement{}, parent);
}

enum class Handing { Waits, GoesOn };

// Six frames of a board on which a line comes and one moves in each, and the image is removed after the third.
std::vector<std::vector<std::byte>> film(MetalDevice& d, Handing handing) {
    const std::unique_ptr<World> w = test_world(0);
    board::Library lib{*w};
    lib.open();
    Renderer r(*w, d, lib.order());
    r.set_scene(put(*w, scene_description(gpu::library_shader(*w, "scene_cull"), gpu::library_shader(*w, "scene"), r.scene().kinds())));
    const ViewParams view{{kBoardSide / 2.0, kBoardSide / 2.0, 0}, 1, {float(kBoardSide), float(kBoardSide)}, 1};
    const std::vector<std::byte> file = image_file(64);
    const Id image = image::create(*w, file.data(), file.size(), Placement{}, lib.root()), moved = line(*w, lib.root(), 0);
    w->step();
    const DeviceHandle first = d.create_texture({kBoardSide, kBoardSide, kWorkingFormat, kUseAttachment});
    render_whole(*w, r, view, first, kBoardSide, kBoardSide);
    d.destroy(first);
    std::vector<DeviceHandle> targets;
    for (int frame = 0; frame < 6; ++frame) {
        if (frame == 3) w->destroy(image);
        line(*w, lib.root(), 100 + 20 * float(frame));
        Placement at;
        at.pos.y = 10 * frame;
        w->set(moved, at);
        w->step();
        targets.push_back(d.create_texture({kBoardSide, kBoardSide, kWorkingFormat, kUseAttachment}));
        d.hold(handing == Handing::GoesOn);
        const RenderResult drawn = r.render(view, targets.back(), kBoardSide, kBoardSide);
        d.hold(false);
        CHECK(drawn.failed.empty());
        CHECK(drawn.refused.empty());
        CHECK(d.send(nullptr));
    }
    std::vector<std::vector<std::byte>> out(targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
        REQUIRE(d.read_texture(targets[i], out[i]));
        d.destroy(targets[i]);
    }
    return out;
}

} // namespace

TEST_CASE("metal write bench") {
    const char* spec = std::getenv("DV_METAL_WRITES_BENCH");
    if (!spec) return;
    int writes = 0;
    size_t size = 0;
    REQUIRE(std::sscanf(spec, "%d,%zu", &writes, &size) == 2);
    REQUIRE(writes > 0);
    REQUIRE(size >= size_t(writes) * 4);
    MetalDevice* d = metal_device();
    REQUIRE(d);
    size = (size + 3) & ~size_t(3);
    const DeviceHandle target = d->create_buffer({size, kUseStorage});
    REQUIRE(target);
    const std::vector<std::byte> data(size, std::byte{42});
    std::vector<double> times;
    for (int frame = 0; frame < 250; ++frame) {
        const auto start = Clock::now();
        size_t at = 0;
        for (int i = 0; i < writes; ++i) {
            const size_t end = ((size / 4) * (i + 1) / writes) * 4;
            d->write_buffer(target, at, std::span(data).subspan(at, end - at));
            at = end;
        }
        if (frame >= 30) times.push_back(ms_since(start));
        REQUIRE(d->send(nullptr));
        if (frame % 3 == 2) REQUIRE(d->submit(nullptr));
    }
    REQUIRE(d->submit(nullptr));
    std::sort(times.begin(), times.end());
    std::printf("metal-write-bench writes=%d bytes=%zu ms-p50/p99=%.3f/%.3f samples=%zu\n", writes, size, times[times.size() / 2], times[size_t((times.size() - 1) * 0.99)], times.size());
    d->destroy(target);
    check_clean();
}

TEST_CASE("metal writes: many ranges, overlapping writes, and a large range keep their bytes") {
    MetalDevice* d = metal_device();
    if (!d) return;
    constexpr size_t size = (1 << 20) + 8192;
    const DeviceHandle many = d->create_buffer({size, kUseStorage}), one = d->create_buffer({size, kUseStorage});
    std::vector<std::byte> want(size);
    for (size_t i = 0; i < size; ++i) want[i] = std::byte(i % 251);
    for (size_t at = 0; at < 4096; at += 16) d->write_buffer(many, at, std::span(want).subspan(at, 16));
    const std::vector<std::byte> different(16, std::byte{99});
    d->write_buffer(many, 0, different);
    d->write_buffer(many, 0, std::span(want).subspan(0, 16));
    std::fill(want.begin() + 17, want.begin() + 22, std::byte{77});
    d->write_buffer(many, 17, std::span(want).subspan(17, 5));
    d->write_buffer(many, 4096, std::span(want).subspan(4096));
    for (size_t at = 0; at < 4096; at += 16) {
        d->write_buffer(one, at, std::span(want).subspan(at, 16));
        CHECK(d->submit(nullptr));
    }
    d->write_buffer(one, 4096, std::span(want).subspan(4096));
    std::vector<std::byte> got;
    REQUIRE(d->read_buffer(many, 0, size, got));
    CHECK(got == want);
    REQUIRE(d->read_buffer(one, 0, size, got));
    CHECK(got == want);
    d->destroy(many);
    d->destroy(one);
    check_clean();
}

TEST_CASE("metal writes: three overlapping frames retain their own writes") {
    MetalDevice* d = metal_device();
    if (!d) return;
    Frames frames(*d);
    const DeviceHandle source = d->create_buffer({kBytes, kUseStorage});
    std::vector<DeviceHandle> copies;
    for (Vec4 colour : {kRed, kGreen, kBlue}) {
        copies.push_back(d->create_buffer({kBytes, kUseStorage}));
        d->write_buffer(source, 0, filled(colour));
        frames.copy(source, copies.back());
        REQUIRE(d->send(nullptr));
        CHECK(d->busy());
    }
    size_t i = 0;
    for (Vec4 colour : {kRed, kGreen, kBlue}) {
        std::vector<std::byte> got;
        REQUIRE(d->read_buffer(copies[i], 0, kBytes, got));
        CHECK(got == filled(colour));
        d->destroy(copies[i++]);
    }
    d->destroy(source);
    check_clean();
}

TEST_CASE("metal writes: staging blocks go after a burst and quiet frames") {
    if (!gpu::device()) return;
    std::string error;
    auto d = MetalDevice::open(&error);
    REQUIRE_MESSAGE(d, error);
    constexpr size_t piece = 64 << 10, count = 1024;
    DeviceHandle target = d->create_buffer({piece * count, kUseStorage});
    REQUIRE(target);
    std::vector<std::byte> bytes(piece, std::byte{42});
    id<MTLDevice> native = (__bridge id<MTLDevice>)d->native_device();
    d->write_buffer(target, 0, std::span(bytes).first(16));
    REQUIRE(d->submit(nullptr));
    const uint64_t before = native.currentAllocatedSize;
    @autoreleasepool {
        for (size_t i = 0; i < count; ++i) d->write_buffer(target, i * piece, bytes);
        REQUIRE(d->submit(nullptr));
        CHECK(native.currentAllocatedSize >= before + (32 << 20));
        for (int frame = 0; frame < 130; ++frame) {
            d->write_buffer(target, 0, std::span(bytes).first(16));
            REQUIRE(d->submit(nullptr));
        }
    }
    CHECK(native.currentAllocatedSize <= before + (4 << 20));
    d->destroy(target);
}

TEST_CASE("metal writes: a large write leaves no staging buffer") {
    if (!gpu::device()) return;
    std::string error;
    auto d = MetalDevice::open(&error);
    REQUIRE_MESSAGE(d, error);
    constexpr size_t size = 8 << 20;
    DeviceHandle target = d->create_buffer({size, kUseStorage});
    REQUIRE(target);
    std::vector<std::byte> bytes(size, std::byte{42});
    id<MTLDevice> native = (__bridge id<MTLDevice>)d->native_device();
    const uint64_t before = native.currentAllocatedSize;
    @autoreleasepool {
        d->write_buffer(target, 0, bytes);
        REQUIRE(d->submit(nullptr));
    }
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (native.currentAllocatedSize > before + (4 << 20) && Clock::now() < until) {
        @autoreleasepool {
            d->write_buffer(target, 0, std::span(bytes).first(16));
            REQUIRE(d->submit(nullptr));
        }
    }
    CHECK(native.currentAllocatedSize <= before + (4 << 20));
    d->destroy(target);
}

TEST_CASE("metal writes: warmed frames make no staging buffers") {
    MetalDevice* d = metal_device();
    if (!d) return;
    id<MTLDevice> gpu = (__bridge id<MTLDevice>)d->native_device();
    const DeviceHandle target = d->create_buffer({2 << 20, kUseStorage});
    const std::vector<std::byte> bytes(4096, std::byte{42});
    const auto frame = [&] {
        for (int i = 0; i < 400; ++i) d->write_buffer(target, i * 4096, bytes);
        CHECK(d->submit(nullptr));
    };
    frame();
    Class type = object_getClass(gpu);
    Method length = class_getInstanceMethod(type, @selector(newBufferWithLength:options:));
    Method data = class_getInstanceMethod(type, @selector(newBufferWithBytes:length:options:));
    REQUIRE(length);
    REQUIRE(data);
    std::atomic<int> count{0};
    auto* counted = &count;
    const auto old_length = reinterpret_cast<id<MTLBuffer> (*)(id, SEL, NSUInteger, MTLResourceOptions)>(method_getImplementation(length));
    const auto old_data = reinterpret_cast<id<MTLBuffer> (*)(id, SEL, const void*, NSUInteger, MTLResourceOptions)>(method_getImplementation(data));
    IMP saved_length = method_setImplementation(length, imp_implementationWithBlock(^id<MTLBuffer>(id obj, NSUInteger n, MTLResourceOptions o) {
        ++*counted;
        return old_length(obj, @selector(newBufferWithLength:options:), n, o);
    }));
    IMP saved_data = method_setImplementation(data, imp_implementationWithBlock(^id<MTLBuffer>(id obj, const void* p, NSUInteger n, MTLResourceOptions o) {
        ++*counted;
        return old_data(obj, @selector(newBufferWithBytes:length:options:), p, n, o);
    }));
    frame();
    imp_removeBlock(method_setImplementation(length, saved_length));
    imp_removeBlock(method_setImplementation(data, saved_data));
    CHECK(count.load() == 0);
    d->destroy(target);
    check_clean();
}

TEST_CASE("metal frames: the CPU goes on while the GPU draws the frame it was handed, and can tell when it is done") {
    MetalDevice* d = metal_device();
    if (!d) return;
    Frames frames(*d);
    const DeviceHandle from = d->create_buffer({kBytes, kUseStorage}), to = d->create_buffer({kBytes, kUseStorage});
    frames.copy(from, to);
    d->hold(true);
    const auto began = Clock::now();
    CHECK(d->submit(nullptr));
    const double held = ms_since(began);
    d->hold(false);
    CHECK(d->send(nullptr));
    CHECK(d->busy());
    const double handed = ms_since(began);
    CHECK(d->submit(nullptr));
    CHECK_FALSE(d->busy());
    const double drawn = ms_since(began);
    INFO("held after " << held << " ms, handed over after " << handed << " ms, drawn after " << drawn << " ms");
    CHECK(held < kWaitMs);
    CHECK(handed < kWaitMs);
    CHECK(drawn > kWaitMs);
    for (DeviceHandle h : {from, to}) d->destroy(h);
    check_clean();
}

TEST_CASE("metal frames: whether the GPU is busy goes by how long the last frame took it") {
    MetalDevice* d = metal_device();
    if (!d) return;
    Frames frames(*d);
    const DeviceHandle from = d->create_buffer({kBytes, kUseStorage}), to = d->create_buffer({kBytes, kUseStorage});
    const auto send = [&] {
        frames.copy(from, to);
        CHECK(d->send(nullptr));
    };
    send();
    CHECK(d->submit(nullptr));

    // What is far from done isn't waited for.
    send();
    auto asked = Clock::now();
    CHECK(d->busy(kFar));
    CHECK(ms_since(asked) < kWaitMs);
    // New work can go behind what is done in time, without a wait.
    CHECK_FALSE(d->busy(kNear));
    CHECK(d->busy());
    // Behind that there is room only when both are done.
    send();
    asked = Clock::now();
    CHECK_FALSE(d->busy(kNear));
    CHECK(ms_since(asked) > kWaitMs);
    CHECK_FALSE(d->busy());

    // What takes longer than the last one did is waited for, here after a short one.
    double took = kWaitMs;
    for (int i = 0; i < 10 && took > kWaitMs / 5; ++i) {
        const auto began = Clock::now();
        d->zero_buffer(to);
        CHECK(d->submit(nullptr));
        took = ms_since(began);
    }
    send();
    work_until(Clock::now() + std::chrono::milliseconds(int(kWaitMs)));
    asked = Clock::now();
    CHECK(d->busy(std::chrono::milliseconds(20)));
    CHECK(ms_since(asked) > 15);
    CHECK(d->submit(nullptr));
    for (DeviceHandle h : {from, to}) d->destroy(h);
    check_clean();
}

TEST_CASE("metal frames: every update has its frame while the GPU draws one within an update, however long recording takes") {
    MetalDevice* d = metal_device();
    if (!d) return;
    Frames frames(*d);
    const DeviceHandle from = d->create_buffer({kBytes, kUseStorage}), to = d->create_buffer({kBytes, kUseStorage});
    double took = 0;
    for (int i = 0; i < 3; ++i) {
        const auto began = Clock::now();
        frames.copy(from, to);
        CHECK(d->submit(nullptr));
        took = ms_since(began);
    }
    using Ms = std::chrono::duration<double, std::milli>;
    const Ms update(took * 1.15), recording(took * 0.4);
    const auto patience = std::chrono::duration_cast<std::chrono::microseconds>(update / 2);
    const auto updates_without_a_frame = [&] {
        int left_out = 0;
        const auto start = Clock::now();
        for (int u = 0; u < 8; ++u) {
            work_until(start + std::chrono::duration_cast<Clock::duration>(update * u));
            if (d->busy(patience)) {
                ++left_out;
                continue;
            }
            work_until(Clock::now() + std::chrono::duration_cast<Clock::duration>(recording));
            frames.copy(from, to);
            CHECK(d->send(nullptr));
        }
        CHECK(d->submit(nullptr));
        return left_out;
    };
    // Once in dozens of tries the GPU of CI's Mac takes a frame longer than an update, which then rightly has none.
    int left_out = updates_without_a_frame();
    for (int again = 0; again < 2 && left_out > 0; ++again) left_out = updates_without_a_frame();
    INFO("a frame takes the GPU " << took << " ms, an update lasts " << update.count() << " ms, recording " << recording.count() << " ms");
    CHECK(left_out == 0);
    for (DeviceHandle h : {from, to}) d->destroy(h);
    check_clean();
}

TEST_CASE("metal frames: the CPU's next writes don't reach a frame the GPU still draws") {
    MetalDevice* d = metal_device();
    if (!d) return;
    Frames frames(*d);
    const DeviceHandle from = d->create_buffer({kBytes, kUseStorage | kUseUpload});
    const DeviceHandle first = d->create_buffer({kBytes, kUseStorage}), second = d->create_buffer({kBytes, kUseStorage});
    const std::vector<std::byte> red = filled(kRed), blue = filled(kBlue, kThreads / 2);
    d->write_buffer(from, 0, red);
    frames.copy(from, first);
    CHECK(d->send(nullptr));
    d->write_buffer(from, 0, blue);
    frames.copy(from, second);
    CHECK(d->send(nullptr));
    std::vector<std::byte> got;
    REQUIRE(d->read_buffer(first, 0, kBytes, got));
    CHECK(got == red);
    std::vector<std::byte> want = red;
    std::copy(blue.begin(), blue.end(), want.begin());
    REQUIRE(d->read_buffer(second, 0, kBytes, got));
    CHECK(got == want);
    for (DeviceHandle h : {from, first, second}) d->destroy(h);
    check_clean();
}

TEST_CASE("metal frames: three frames in a row each show their own colour") {
    MetalDevice* d = metal_device();
    if (!d) return;
    Frames frames(*d);
    const DeviceHandle colour = d->create_buffer({kBytes, kUseStorage | kUseUpload});
    constexpr Vec4 shown[] = {kRed, kGreen, kBlue};
    std::vector<DeviceHandle> targets, copies;
    for (Vec4 c : shown) {
        targets.push_back(new_target(*d));
        copies.push_back(d->create_buffer({kBytes, kUseStorage}));
        d->write_buffer(colour, 0, filled(c));
        frames.copy(colour, copies.back());
        frames.draw_colour(copies.back(), colour, targets.back());
        CHECK(d->send(nullptr));
    }
    for (size_t i = 0; i < std::size(shown); ++i) {
        INFO("frame " << i);
        check_shows(*d, targets[i], shown[i]);
    }
    for (DeviceHandle h : targets) d->destroy(h);
    for (DeviceHandle h : copies) d->destroy(h);
    d->destroy(colour);
    check_clean();
}

TEST_CASE("metal frames: an image removed while a frame still draws it is drawn, and its memory comes back after the frame") {
    MetalDevice* d = metal_device();
    if (!d) return;
    constexpr uint32_t kImageSide = 2048;
    const TextureInfo info{kImageSide, kImageSide, kWorkingFormat, kUseSampled};
    const auto pixels = [&](Vec4 c) {
        const uint16_t half[4] = {to_half(c.x), to_half(c.y), to_half(c.z), to_half(c.w)};
        std::vector<std::byte> out(size_t(kImageSide) * kImageSide * sizeof(half));
        for (size_t at = 0; at < out.size(); at += sizeof(half)) std::memcpy(out.data() + at, half, sizeof(half));
        return out;
    };
    id<MTLDevice> gpu = (__bridge id<MTLDevice>)d->native_device();
    Frames frames(*d);
    const DeviceHandle one = d->create_buffer({kBytes, kUseStorage | kUseUpload}), copied = d->create_buffer({kBytes, kUseStorage});
    d->write_buffer(one, 0, filled({1, 1, 1, 1}));
    const DeviceHandle target = new_target(*d), next_target = new_target(*d);
    const DeviceHandle image = d->create_texture(info);
    d->write_texture(image, pixels(kRed));
    REQUIRE(d->submit(nullptr));

    frames.copy(one, copied);
    frames.draw_image(copied, image, target);
    CHECK(d->send(nullptr));
    d->destroy(image);
    const DeviceHandle next = d->create_texture(info);
    d->write_texture(next, pixels(kBlue));
    frames.draw_image(copied, next, next_target);
    const uint64_t both = gpu.currentAllocatedSize;
    CHECK(d->send(nullptr));
    check_shows(*d, target, kRed);
    check_shows(*d, next_target, kBlue);
    const uint64_t one_left = gpu.currentAllocatedSize;
    INFO(both << " bytes with both images, " << one_left << " after the frame");
    // The removed image, and the bytes the second one came in.
    CHECK(one_left + 2 * uint64_t(kImageSide) * kImageSide * bytes_per_pixel(kWorkingFormat) <= both);
    for (DeviceHandle h : {one, copied, target, next_target, next}) d->destroy(h);
    check_clean();
}

TEST_CASE("metal frames: a board that changes in every frame looks the same as when the CPU waits for each") {
    MetalDevice* d = metal_device();
    if (!d || !gpu::draws_scenes()) return;
    const auto waited = film(*d, Handing::Waits), handed = film(*d, Handing::GoesOn);
    for (size_t i = 0; i < waited.size(); ++i) {
        INFO("frame " << i);
        CHECK(handed[i] == waited[i]);
        if (i) CHECK(waited[i] != waited[i - 1]);
    }
    check_clean();
}

TEST_CASE("metal frames: a frame the GPU failed is reported once, with its reason, and the next one is drawn") {
    std::string opened;
    const std::unique_ptr<MetalDevice> d = gpu::device() ? MetalDevice::open(&opened) : nullptr;
    if (!d) return;
    const DeviceHandle target = new_target(*d);
    const auto clear = [&](Vec4 colour) {
        RenderPassInfo pass;
        pass.colors = {{target, Load::Clear, colour}};
        pass.width = pass.height = kSide;
        d->begin_render_pass(pass);
        d->end_render_pass();
    };
    int reports = 0;
    std::string error;
    {
        const FailingGpu failing((__bridge id<MTLDevice>)d->native_device());
        clear(kRed);
        reports += !d->send(&error);
        while (d->busy()) std::this_thread::yield();
    }
    clear(kGreen);
    reports += !d->send(&error);
    CHECK(reports == 1);
    CHECK(error.find(kReason) != std::string::npos);
    CHECK(d->errors() == 1);
    CHECK(d->first_error() == error);
    CHECK(d->submit(nullptr));
    check_shows(*d, target, kGreen);
}
