#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <atomic>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <thread>

#include "apple/metal_device.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/renderer.hpp"
#include "board.hpp"
#include "measure.hpp"
#include "show.hpp"

namespace big {

namespace {

using namespace dv::render;

constexpr uint32_t kIPadMethods = 1u << uint32_t(dv::RenderMethod::IPadNative);
constexpr uint32_t kWidth = uint32_t(kScreen.x * kScreenScale), kHeight = uint32_t(kScreen.y * kScreenScale);

// Adds up how long the GPU took for every command buffer.
class GpuClock {
public:
    explicit GpuClock(id<MTLDevice> gpu) {
        commit_ = class_getInstanceMethod(object_getClass([[gpu newCommandQueue] commandBuffer]), @selector(commit));
        const auto real = reinterpret_cast<void (*)(id, SEL)>(method_getImplementation(commit_));
        real_ = method_setImplementation(commit_, imp_implementationWithBlock(^(id<MTLCommandBuffer> buffer) {
            ++open_;
            [buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
                ns_ += uint64_t((done.GPUEndTime - done.GPUStartTime) * 1e9);
                --open_;
            }];
            real(buffer, @selector(commit));
        }));
    }
    ~GpuClock() { imp_removeBlock(method_setImplementation(commit_, real_)); }
    GpuClock(const GpuClock&) = delete;
    GpuClock& operator=(const GpuClock&) = delete;
    double take_ms() {
        while (open_) std::this_thread::yield();
        return double(ns_.exchange(0)) / 1e6;
    }

private:
    Method commit_;
    IMP real_;
    std::atomic<uint64_t> ns_{0};
    std::atomic<int> open_{0};
};

// A shader as the GPU tests hand it on: each part as its 64-bit length, then its bytes; the record first, then what it names.
dv::Hash128 shader(dv::World& w, const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<std::vector<std::byte>> parts;
    for (uint64_t size = 0; file.read(reinterpret_cast<char*>(&size), sizeof(size));) {
        parts.emplace_back(size);
        file.read(reinterpret_cast<char*>(parts.back().data()), std::streamsize(size));
    }
    const std::optional<Shader> record = parts.empty() ? std::nullopt : decode_shader(parts[0]);
    if (!record) throw std::runtime_error("no shader in " + path);
    for (size_t i = 1; i < parts.size(); ++i) w.payloads().pin(w.payloads().put(parts[i].data(), parts[i].size(), w.step_number()), true);
    const dv::Hash128 h = put(w, *record);
    w.payloads().pin(h, true);
    return h;
}

// Draws as the app does: the background, then the board into a display texture's format, handed to the GPU in one go.
class MetalShow final : public Show {
public:
    MetalShow(dv::World& w, const dv::order::Index& order, const std::string& shaders) : device_(opened()), clock_(gpu()), renderer_(w, *device_, order) {
        const dv::Hash128 scene = put(w, scene_description(shader(w, shaders + "/scene_cull.shader"), shader(w, shaders + "/scene.shader"), renderer_.scene().kinds()));
        w.payloads().pin(scene, true);
        renderer_.set_scene(scene);
        target_ = device_->create_texture({kWidth, kHeight, kWorkingFormat, kUseAttachment});
        print("{\"case\":\"gpu\",\"name\":\"%s\",\"width\":%u,\"height\":%u}", device_->description().c_str(), kWidth, kHeight);
    }
    ~MetalShow() override { device_->destroy(target_); }

    Frame frame(const ViewParams& view, double now) override {
        const Clock::time_point began = Clock::now();
        device_->hold(true);
        RenderPassInfo under;
        under.colors = {{target_, Load::Clear, {1, 1, 1, 1}}};
        under.uses = {{target_, Access::Color}};
        under.width = kWidth;
        under.height = kHeight;
        device_->begin_render_pass(under);
        device_->end_render_pass();
        RenderOptions options;
        options.clear = false;
        options.methods = kIPadMethods;
        options.shown_at = now;
        const RenderResult drawn = renderer_.render(view, target_, kWidth, kHeight, options);
        device_->hold(false);
        Frame out;
        out.problem = drawn.failed;
        if (!drawn.refused.empty()) out.problem = std::to_string(drawn.refused.size()) + " refused, the first: " + drawn.refused.front().reason;
        device_->send(&out.problem);
        out.cpu_ms = ms_since(began);
        while (device_->busy()) std::this_thread::yield();
        out.gpu_ms = clock_.take_ms();
        return out;
    }
    double gpu_mb() const override { return double(gpu().currentAllocatedSize) / 1e6; }

private:
    static std::unique_ptr<MetalDevice> opened() {
        std::string error;
        std::unique_ptr<MetalDevice> d = MetalDevice::open(&error);
        if (!d) throw std::runtime_error("no Metal device: " + error);
        return d;
    }
    id<MTLDevice> gpu() const { return (__bridge id<MTLDevice>)device_->native_device(); }

    std::unique_ptr<MetalDevice> device_;
    GpuClock clock_;
    Renderer renderer_;
    DeviceHandle target_ = kNoHandle;
};

} // namespace

std::unique_ptr<Show> open_show(dv::World& w, const dv::order::Index& order, const std::string& shaders) { return std::make_unique<MetalShow>(w, order, shaders); }

} // namespace big
