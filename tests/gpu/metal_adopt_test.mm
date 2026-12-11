#include <doctest/doctest.h>

#import <Metal/Metal.h>

#include <cstring>

#include "apple/metal_device.hpp"
#include "davinci/render/colour.hpp"
#include "gpu/gpu_device.hpp"

// Textures the iPad app makes outside the device, such as its display's drawables, which the renderer draws into.
using namespace dv::render;

namespace {

constexpr uint32_t kSide = 8;

MetalDevice* metal_device() { return dynamic_cast<MetalDevice*>(gpu::device()); }

id<MTLTexture> outside_texture(MetalDevice& d, MTLPixelFormat format, MTLTextureUsage usage) {
    id<MTLDevice> gpu = (__bridge id<MTLDevice>)d.native_device();
    MTLTextureDescriptor* t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:kSide height:kSide mipmapped:NO];
    t.storageMode = MTLStorageModePrivate;
    t.usage = usage;
    return [gpu newTextureWithDescriptor:t];
}

TextureInfo drawable_info() { return {kSide, kSide, kWorkingFormat, kUseAttachment}; }

} // namespace

TEST_CASE("metal: a texture made outside the device is held and drawn into like its own") {
    MetalDevice* d = metal_device();
    if (!d) return;
    DeviceHandle target = kNoHandle;
    @autoreleasepool {
        id<MTLTexture> made = outside_texture(*d, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget);
        bool exists = made != nil;
        REQUIRE(exists);
        target = d->adopt_texture((__bridge void*)made, drawable_info());
    }
    REQUIRE(target != kNoHandle);
    RenderPassInfo pass;
    pass.colors = {{target, Load::Clear, {0.25f, 0.5f, 0.75f, 1}}};
    pass.uses = {{target, Access::Color}};
    pass.width = pass.height = kSide;
    d->begin_render_pass(pass);
    d->end_render_pass();
    std::string failed;
    REQUIRE_MESSAGE(d->submit(&failed), failed);
    std::vector<std::byte> pixels;
    REQUIRE(d->read_texture(target, pixels));
    const uint16_t want[4] = {to_half(0.25f), to_half(0.5f), to_half(0.75f), to_half(1)};
    REQUIRE(pixels.size() == size_t(kSide) * kSide * sizeof(want));
    for (size_t at = 0; at < pixels.size(); at += sizeof(want)) CHECK(std::memcmp(pixels.data() + at, want, sizeof(want)) == 0);
    d->destroy(target);
    CHECK(gpu::problems().empty());
}

TEST_CASE("metal: a texture made outside the device is refused unless its size, format and usage are the info's") {
    MetalDevice* d = metal_device();
    if (!d) return;
    id<MTLTexture> made = outside_texture(*d, MTLPixelFormatRGBA16Float, MTLTextureUsageRenderTarget);
    void* texture = (__bridge void*)made;
    TextureInfo wider = drawable_info(), taller = drawable_info(), other_format = drawable_info(), sampled = drawable_info();
    wider.width += 1;
    taller.height += 1;
    other_format.format = Format::RGBA8Unorm;
    sampled.usage |= kUseSampled;
    CHECK(d->adopt_texture(texture, wider) == kNoHandle);
    CHECK(d->adopt_texture(texture, taller) == kNoHandle);
    CHECK(d->adopt_texture(texture, other_format) == kNoHandle);
    CHECK(d->adopt_texture(texture, sampled) == kNoHandle);
    CHECK(d->adopt_texture(nullptr, drawable_info()) == kNoHandle);
    DeviceHandle fits = d->adopt_texture(texture, drawable_info());
    CHECK(fits != kNoHandle);
    d->destroy(fits);
}
