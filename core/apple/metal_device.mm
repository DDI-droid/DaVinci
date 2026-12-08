#include "apple/metal_device.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <TargetConditionals.h>

#include <algorithm>
#include <cstring>
#include <vector>

#if !__has_feature(objc_arc)
#error "metal_device.mm is built with ARC (-fobjc-arc)"
#endif

namespace dv::render {

namespace {

// Offsets of buffers bound to shaders, as MoltenVK sets them: 16 on Apple GPUs, 256 on others and in the simulator.
constexpr uint64_t kAppleBindingAlignment = 16;
constexpr uint64_t kOtherBindingAlignment = 256;
constexpr uint64_t kMinBufferBytes = 16;
// macOS blits copy between buffers in whole words; iOS copies any bytes.
constexpr uint64_t kWord = 4;

// Device-made resources are tracked: Metal orders the work that touches them, so the device places no barriers.
constexpr MTLResourceOptions kPrivate = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked;
constexpr MTLResourceOptions kShared = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked;

uint64_t word_floor(uint64_t v) { return v & ~(kWord - 1); }
uint64_t word_ceil(uint64_t v) { return align_up(v, kWord); }

MTLPixelFormat mtl_format(Format f) {
    switch (f) {
    case Format::RGBA8Unorm: return MTLPixelFormatRGBA8Unorm;
    case Format::RGBA16Float: return MTLPixelFormatRGBA16Float;
    case Format::RGBA32Float: return MTLPixelFormatRGBA32Float;
    case Format::R8Unorm: return MTLPixelFormatR8Unorm;
    case Format::R16Float: return MTLPixelFormatR16Float;
    case Format::R32Float: return MTLPixelFormatR32Float;
    case Format::RG16Float: return MTLPixelFormatRG16Float;
    case Format::RG32Float: return MTLPixelFormatRG32Float;
    case Format::R32Uint: return MTLPixelFormatR32Uint;
    case Format::Depth32Float: return MTLPixelFormatDepth32Float;
    }
    return MTLPixelFormatInvalid;
}

MTLTextureUsage mtl_usage(uint32_t usage) {
    MTLTextureUsage u = MTLTextureUsageUnknown;
    if (usage & kUseSampled) u |= MTLTextureUsageShaderRead;
    if (usage & kUseStorageTexture) u |= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    if (usage & kUseAttachment) u |= MTLTextureUsageRenderTarget;
    return u;
}

MTLSamplerAddressMode mtl_address(Address a) {
    return a == Address::Repeat ? MTLSamplerAddressModeRepeat : a == Address::Mirror ? MTLSamplerAddressModeMirrorRepeat
                                                                                     : MTLSamplerAddressModeClampToEdge;
}

MTLLoadAction mtl_load(Load l) { return l == Load::Clear ? MTLLoadActionClear : l == Load::Discard ? MTLLoadActionDontCare : MTLLoadActionLoad; }

#if TARGET_OS_OSX
// macOS copies a range that starts or ends inside a word with this kernel, as MoltenVK does.
constexpr const char* kCopyBytesSource = R"(
#include <metal_stdlib>
using namespace metal;
struct Range { ulong at; uint count; };
kernel void copy_bytes(device const uchar* from [[buffer(0)]], device uchar* to [[buffer(1)]], constant Range& range [[buffer(2)]],
                       uint i [[thread_position_in_grid]]) {
    if (i < range.count) to[range.at + i] = from[i];
}
)";
constexpr NSUInteger kCopyBytesGroup = 64;

struct CopyRange {
    uint64_t at;
    uint32_t count;
};
#endif

enum class ObjectKind : uint8_t { Free, Buffer, Texture, Sampler };

struct Object {
    ObjectKind kind = ObjectKind::Free;
    id<MTLBuffer> buffer = nil;
    id<MTLTexture> texture = nil;
    id<MTLSamplerState> sampler = nil;
    uint64_t bytes = 0;
    TextureInfo info;
};

} // namespace

struct MetalDevice::Impl {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLCommandBuffer> cmd = nil;
    id<MTLBlitCommandEncoder> blit = nil;
    id<MTLComputeCommandEncoder> compute = nil;
    id<MTLRenderCommandEncoder> render = nil;
#if TARGET_OS_OSX
    id<MTLComputePipelineState> copier = nil;
#endif
    std::vector<Object> objects{Object{}};
    std::vector<DeviceHandle> free_handles;
    uint32_t errors = 0;
    std::string first_error;

    Object& at(DeviceHandle h);
    DeviceHandle add(Object o);
    id<MTLCommandBuffer> commands();
    id<MTLBlitCommandEncoder> blitter();
    id<MTLComputeCommandEncoder> computer();
    void end_copies();
    void copy_into(id<MTLBuffer> from, id<MTLBuffer> to, uint64_t at, uint64_t size);
#if TARGET_OS_OSX
    void copy_bytes(id<MTLBuffer> from, id<MTLBuffer> to, uint64_t at, uint64_t size);
#endif
    void finish();
};

Object& MetalDevice::Impl::at(DeviceHandle h) {
    DV_CHECK(h < objects.size(), "no Metal resource %u", h);
    return objects[h];
}

DeviceHandle MetalDevice::Impl::add(Object o) {
    if (!free_handles.empty()) {
        DeviceHandle h = free_handles.back();
        free_handles.pop_back();
        objects[h] = std::move(o);
        return h;
    }
    objects.push_back(std::move(o));
    return DeviceHandle(objects.size() - 1);
}

id<MTLCommandBuffer> MetalDevice::Impl::commands() {
    if (!cmd) cmd = [queue commandBuffer];
    return cmd;
}

id<MTLBlitCommandEncoder> MetalDevice::Impl::blitter() {
    DV_CHECK(!render, "copies are made outside render passes");
    if (compute) {
        [compute endEncoding];
        compute = nil;
    }
    if (!blit) blit = [commands() blitCommandEncoder];
    return blit;
}

id<MTLComputeCommandEncoder> MetalDevice::Impl::computer() {
    DV_CHECK(!render, "dispatches are made outside render passes");
    if (blit) {
        [blit endEncoding];
        blit = nil;
    }
    if (!compute) compute = [commands() computeCommandEncoder];
    return compute;
}

void MetalDevice::Impl::end_copies() {
    [blit endEncoding];
    [compute endEncoding];
    blit = nil;
    compute = nil;
}

// Copies `size` bytes from the start of `from` into `to` at `at`.
void MetalDevice::Impl::copy_into(id<MTLBuffer> from, id<MTLBuffer> to, uint64_t at, uint64_t size) {
#if TARGET_OS_OSX
    if (at % kWord || size % kWord) {
        copy_bytes(from, to, at, size);
        return;
    }
#endif
    [blitter() copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:at size:size];
}

#if TARGET_OS_OSX
void MetalDevice::Impl::copy_bytes(id<MTLBuffer> from, id<MTLBuffer> to, uint64_t at, uint64_t size) {
    DV_CHECK(size <= UINT32_MAX, "a byte copy of %llu bytes", (unsigned long long)size);
    if (!copier) {
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@(kCopyBytesSource) options:nil error:&error];
        id<MTLFunction> kernel = [library newFunctionWithName:@"copy_bytes"];
        if (kernel) copier = [device newComputePipelineStateWithFunction:kernel error:&error];
        DV_CHECK(copier, "the byte copy kernel did not build: %s", error ? error.localizedDescription.UTF8String : "no kernel");
    }
    id<MTLComputeCommandEncoder> c = computer();
    CopyRange range{at, uint32_t(size)};
    [c setComputePipelineState:copier];
    [c setBuffer:from offset:0 atIndex:0];
    [c setBuffer:to offset:0 atIndex:1];
    [c setBytes:&range length:sizeof(range) atIndex:2];
    [c dispatchThreadgroups:MTLSizeMake((size + kCopyBytesGroup - 1) / kCopyBytesGroup, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(kCopyBytesGroup, 1, 1)];
}
#endif

void MetalDevice::Impl::finish() {
    if (!cmd) return;
    DV_CHECK(!render, "submitted inside a render pass");
    end_copies();
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status == MTLCommandBufferStatusError && errors++ == 0)
        first_error = cmd.error ? std::string(cmd.error.localizedDescription.UTF8String) : "a command buffer failed";
    cmd = nil;
}

MetalDevice::MetalDevice(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
MetalDevice::~MetalDevice() = default;

std::unique_ptr<MetalDevice> MetalDevice::open(std::string* error) {
    @autoreleasepool {
        auto impl = std::make_unique<Impl>();
        impl->device = MTLCreateSystemDefaultDevice();
#if TARGET_OS_OSX
        // A process without a window may get no default device; any GPU of the Mac serves.
        if (!impl->device) impl->device = MTLCopyAllDevices().firstObject;
#endif
        if (impl->device) impl->queue = [impl->device newCommandQueue];
        if (!impl->queue) {
            if (error) *error = impl->device ? "Metal made no command queue" : "no Metal device";
            return nullptr;
        }
        return std::unique_ptr<MetalDevice>(new MetalDevice(std::move(impl)));
    }
}

std::string MetalDevice::description() const { return impl_->device.name.UTF8String; }

uint32_t MetalDevice::errors() const { return impl_->errors; }

std::string MetalDevice::first_error() const { return impl_->first_error; }

uint32_t MetalDevice::features() const {
    uint32_t f = kFeatureCompute | kFeatureIndirect | kFeatureDepth | kFeaturePersistent;
    // Descriptions blend by default, and RGBA32Float blends where 32-bit floats filter (MoltenVK's format table).
    if (impl_->device.supports32BitFloatFiltering) f |= kFeatureFloat32Targets;
    return f;
}

uint64_t MetalDevice::binding_alignment() const {
#if TARGET_OS_SIMULATOR
    return kOtherBindingAlignment;
#else
    return [impl_->device supportsFamily:MTLGPUFamilyApple3] ? kAppleBindingAlignment : kOtherBindingAlignment;
#endif
}

DeviceHandle MetalDevice::create_buffer(const BufferInfo& info) {
    bool host = info.usage & (kUseUpload | kUseReadback);
    Object o;
    o.kind = ObjectKind::Buffer;
    o.bytes = std::max(info.bytes, kMinBufferBytes);
    o.buffer = [impl_->device newBufferWithLength:word_ceil(o.bytes) options:host ? kShared : kPrivate];
    return o.buffer ? impl_->add(std::move(o)) : kNoHandle;
}

DeviceHandle MetalDevice::create_texture(const TextureInfo& info) {
    if (!info.width || !info.height) return kNoHandle;
    @autoreleasepool {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtl_format(info.format)
                                                                                     width:info.width
                                                                                    height:info.height
                                                                                 mipmapped:NO];
        d.resourceOptions = kPrivate;
        d.usage = mtl_usage(info.usage);
        Object o;
        o.kind = ObjectKind::Texture;
        o.info = info;
        o.texture = [impl_->device newTextureWithDescriptor:d];
        return o.texture ? impl_->add(std::move(o)) : kNoHandle;
    }
}

DeviceHandle MetalDevice::create_sampler(const SamplerInfo& info) {
    MTLSamplerDescriptor* s = [MTLSamplerDescriptor new];
    s.minFilter = s.magFilter = info.filter == Filter::Linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    s.mipFilter = MTLSamplerMipFilterNotMipmapped;
    s.sAddressMode = s.tAddressMode = s.rAddressMode = mtl_address(info.address);
    Object o;
    o.kind = ObjectKind::Sampler;
    o.sampler = [impl_->device newSamplerStateWithDescriptor:s];
    return o.sampler ? impl_->add(std::move(o)) : kNoHandle;
}

DeviceHandle MetalDevice::create_pipeline(const PipelineInfo&, std::string* error) {
    if (error) *error = "Metal pipelines wait for the shader record's Metal source (R7)";
    return kNoHandle;
}

// Recorded work keeps what it uses: command buffers retain their resources until the GPU is done.
void MetalDevice::destroy(DeviceHandle h) {
    Impl& m = *impl_;
    if (h == kNoHandle || h >= m.objects.size() || m.objects[h].kind == ObjectKind::Free) return;
    m.objects[h] = Object{};
    m.free_handles.push_back(h);
}

void MetalDevice::write_buffer(DeviceHandle buffer, uint64_t offset, std::span<const std::byte> bytes) {
    Impl& m = *impl_;
    Object& o = m.at(buffer);
    DV_CHECK(o.kind == ObjectKind::Buffer && offset + bytes.size() <= o.bytes, "a write outside a buffer");
    if (bytes.empty()) return;
    if (o.buffer.storageMode == MTLStorageModeShared) {
        std::memcpy(static_cast<std::byte*>(o.buffer.contents) + offset, bytes.data(), bytes.size());
        return;
    }
    @autoreleasepool {
        id<MTLBuffer> stage = [m.device newBufferWithBytes:bytes.data() length:bytes.size() options:kShared];
        m.copy_into(stage, o.buffer, offset, bytes.size());
    }
}

void MetalDevice::write_texture(DeviceHandle texture, std::span<const std::byte> pixels) {
    Impl& m = *impl_;
    Object& o = m.at(texture);
    uint64_t row = uint64_t(o.info.width) * bytes_per_pixel(o.info.format);
    DV_CHECK(o.kind == ObjectKind::Texture && pixels.size() == row * o.info.height, "write_texture takes the whole texture, tightly packed");
    @autoreleasepool {
        id<MTLBuffer> stage = [m.device newBufferWithBytes:pixels.data() length:pixels.size() options:kShared];
        [m.blitter() copyFromBuffer:stage
                       sourceOffset:0
                  sourceBytesPerRow:row
                sourceBytesPerImage:0
                         sourceSize:MTLSizeMake(o.info.width, o.info.height, 1)
                          toTexture:o.texture
                   destinationSlice:0
                   destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
}

void MetalDevice::begin_render_pass(const RenderPassInfo& info) {
    Impl& m = *impl_;
    DV_CHECK(!m.render, "a render pass began inside another");
    @autoreleasepool {
        m.end_copies();
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        for (size_t i = 0; i < info.colors.size(); ++i) {
            const Target& t = info.colors[i];
            MTLRenderPassColorAttachmentDescriptor* a = pass.colorAttachments[i];
            a.texture = m.at(t.texture).texture;
            a.loadAction = mtl_load(t.load);
            a.storeAction = MTLStoreActionStore;
            a.clearColor = MTLClearColorMake(t.clear.x, t.clear.y, t.clear.z, t.clear.w);
        }
        if (info.depth.texture) {
            pass.depthAttachment.texture = m.at(info.depth.texture).texture;
            pass.depthAttachment.loadAction = mtl_load(info.depth.load);
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth = info.depth.clear.x;
        }
        m.render = [m.commands() renderCommandEncoderWithDescriptor:pass];
        [m.render setViewport:MTLViewport{0, 0, double(info.width), double(info.height), 0, 1}];
        [m.render setScissorRect:MTLScissorRect{0, 0, info.width, info.height}];
    }
}

void MetalDevice::end_render_pass() {
    Impl& m = *impl_;
    [m.render endEncoding];
    m.render = nil;
}

void MetalDevice::execute(const Call&) { DV_CHECK(false, "a Metal call needs a Metal pipeline, which waits for R7"); }

void MetalDevice::submit() {
    @autoreleasepool {
        impl_->finish();
    }
}

bool MetalDevice::read_texture(DeviceHandle texture, std::vector<std::byte>& out) {
    Impl& m = *impl_;
    Object& o = m.at(texture);
    if (o.kind != ObjectKind::Texture) return false;
    uint64_t row = uint64_t(o.info.width) * bytes_per_pixel(o.info.format), bytes = row * o.info.height;
    @autoreleasepool {
        id<MTLBuffer> stage = [m.device newBufferWithLength:bytes options:kShared];
        [m.blitter() copyFromTexture:o.texture
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(o.info.width, o.info.height, 1)
                            toBuffer:stage
                   destinationOffset:0
              destinationBytesPerRow:row
            destinationBytesPerImage:0];
        m.finish();
        const auto* data = static_cast<const std::byte*>(stage.contents);
        out.assign(data, data + bytes);
    }
    return true;
}

bool MetalDevice::read_buffer(DeviceHandle buffer, uint64_t offset, uint64_t size, std::vector<std::byte>& out) {
    Impl& m = *impl_;
    Object& o = m.at(buffer);
    if (o.kind != ObjectKind::Buffer || offset + size > o.bytes) return false;
    out.clear();
    if (!size) return true;
    @autoreleasepool {
        id<MTLBuffer> from = o.buffer;
        uint64_t skip = offset;
        if (from.storageMode != MTLStorageModeShared) {
            // The whole words around the range, which blits copy on every platform.
            uint64_t start = word_floor(offset), span = word_ceil(offset + size) - start;
            id<MTLBuffer> stage = [m.device newBufferWithLength:span options:kShared];
            [m.blitter() copyFromBuffer:o.buffer sourceOffset:start toBuffer:stage destinationOffset:0 size:span];
            from = stage;
            skip = offset - start;
        }
        m.finish();
        const auto* data = static_cast<const std::byte*>(from.contents) + skip;
        out.assign(data, data + size);
    }
    return true;
}

} // namespace dv::render
