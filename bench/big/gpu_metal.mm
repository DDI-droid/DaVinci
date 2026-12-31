#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <atomic>
#include <stdexcept>
#include <thread>

#include "apple/metal_device.hpp"
#include "measure.hpp"
#include "show.hpp"

namespace big {

namespace {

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

class MetalGpu final : public Gpu {
public:
    MetalGpu() : device_(opened()), clock_(gpu()) { print("{\"case\":\"gpu\",\"name\":\"%s\"}", device_->description().c_str()); }

    dv::render::Device& device() override { return *device_; }
    void begin() override { device_->hold(true); }
    void send(std::string& problem) override {
        device_->hold(false);
        device_->send(&problem);
    }
    double wait_ms() override {
        while (device_->busy()) std::this_thread::yield();
        return clock_.take_ms();
    }
    double mb() const override { return double(gpu().currentAllocatedSize) / 1e6; }

private:
    static std::unique_ptr<dv::render::MetalDevice> opened() {
        std::string error;
        std::unique_ptr<dv::render::MetalDevice> d = dv::render::MetalDevice::open(&error);
        if (!d) throw std::runtime_error("no Metal device: " + error);
        return d;
    }
    id<MTLDevice> gpu() const { return (__bridge id<MTLDevice>)device_->native_device(); }

    std::unique_ptr<dv::render::MetalDevice> device_;
    GpuClock clock_;
};

} // namespace

std::unique_ptr<Gpu> open_gpu() { return std::make_unique<MetalGpu>(); }

} // namespace big
