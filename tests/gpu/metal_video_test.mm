#include <doctest/doctest.h>

#import <Metal/Metal.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "apple/metal_device.hpp"
#include "apple/surface_gpu.hpp"
#include "davinci/payloads.hpp"
#include "gpu/gpu_device.hpp"
#include "test_world.hpp"

// Videos as VideoToolbox and Metal bring them to a frame on an iPad.
using namespace dv;
using namespace dv::render;

namespace {

MetalDevice* metal_device() { return gpu::draws_scenes() ? dynamic_cast<MetalDevice*>(gpu::device()) : nullptr; }

} // namespace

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
