#include "apple/metal_device.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <TargetConditionals.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

#if !__has_feature(objc_arc)
#error "metal_device.mm is built with ARC (-fobjc-arc)"
#endif

namespace dv::render {

namespace {

// The largest 2D texture on every Apple GPU family the app runs on (Metal feature set tables).
constexpr uint32_t kMaxTextureSize = 16384;

// Offsets of buffers bound to shaders, as MoltenVK sets them: 16 on Apple GPUs, 256 on others and in the simulator.
constexpr uint64_t kAppleBindingAlignment = 16;
constexpr uint64_t kOtherBindingAlignment = 256;
constexpr uint64_t kMinBufferBytes = 16;
constexpr uint64_t kStagingBlockBytes = 1 << 20;
// macOS blits copy between buffers in whole words; iOS copies any bytes.
constexpr uint64_t kWord = 4;
// The Metal Shading Language version SPIRV-Cross writes on the node.
constexpr MTLLanguageVersion kMslVersion = MTLLanguageVersion3_0;
// Both backends see the same window-space triangle, and the Vulkan backend's front faces are counter-clockwise.
constexpr MTLWinding kFrontFacing = MTLWindingCounterClockwise;

// Device-made resources are tracked: Metal orders the work that touches them, so the device places no barriers.
constexpr MTLResourceOptions kPrivate = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked;
constexpr MTLResourceOptions kShared = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked;

uint64_t word_floor(uint64_t v) { return v & ~(kWord - 1); }
uint64_t word_ceil(uint64_t v) { return align_up(v, kWord); }

std::string described(NSError* error, const char* otherwise) { return error ? std::string(error.localizedDescription.UTF8String) : otherwise; }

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
    case Format::RGBA8Srgb: return MTLPixelFormatRGBA8Unorm_sRGB;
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

MTLPrimitiveType mtl_primitive(Topology t) {
    switch (t) {
    case Topology::Triangles: return MTLPrimitiveTypeTriangle;
    case Topology::TriangleStrip: return MTLPrimitiveTypeTriangleStrip;
    case Topology::Lines: return MTLPrimitiveTypeLine;
    case Topology::LineStrip: return MTLPrimitiveTypeLineStrip;
    case Topology::Points: return MTLPrimitiveTypePoint;
    }
    return MTLPrimitiveTypeTriangle;
}

MTLCullMode mtl_cull(Cull c) { return c == Cull::Back ? MTLCullModeBack : c == Cull::Front ? MTLCullModeFront : MTLCullModeNone; }

// Premultiplied colour: Over is src + dst * (1 - src.a) for colour and alpha alike.
void set_blend(MTLRenderPipelineColorAttachmentDescriptor* a, Blend b) {
    a.writeMask = MTLColorWriteMaskAll;
    if (b == Blend::Replace) return;
    a.blendingEnabled = YES;
    a.sourceRGBBlendFactor = a.sourceAlphaBlendFactor = MTLBlendFactorOne;
    a.destinationRGBBlendFactor = a.destinationAlphaBlendFactor = b == Blend::Add ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
    a.rgbBlendOperation = a.alphaBlendOperation = MTLBlendOperationAdd;
}

} // namespace

// No reassociation, NaN and infinity kept, precise functions.
MTLCompileOptions* msl_options() {
    MTLCompileOptions* o = [MTLCompileOptions new];
    o.languageVersion = kMslVersion;
    if (@available(iOS 18.0, macOS 15.0, *)) {
        o.mathMode = MTLMathModeSafe;
        o.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsPrecise;
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        o.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }
    return o;
}

namespace {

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

enum class ObjectKind : uint8_t { Free, Buffer, Texture, Sampler, Pipeline };

struct Object {
    ObjectKind kind = ObjectKind::Free;
    id<MTLBuffer> buffer = nil;
    // The last sending whose work uses this buffer.
    uint64_t used_in = 0;
    id<MTLTexture> texture = nil;
    id<MTLSamplerState> sampler = nil;
    uint64_t bytes = 0;
    TextureInfo info;
    id<MTLRenderPipelineState> draw = nil;
    id<MTLDepthStencilState> depth = nil;
    MTLPrimitiveType primitive = MTLPrimitiveTypeTriangle;
    MTLCullMode cull = MTLCullModeNone;
    id<MTLComputePipelineState> dispatch = nil;
    MTLSize threads = MTLSizeMake(1, 1, 1);
};

using Clock = std::chrono::steady_clock;

} // namespace

struct MetalDevice::Impl {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    MTLCompileOptions* compile = nil;
    id<MTLCommandBuffer> cmd = nil;
    id<MTLBlitCommandEncoder> blit = nil;
    id<MTLComputeCommandEncoder> compute = nil;
    id<MTLRenderCommandEncoder> render = nil;
#if TARGET_OS_OSX
    id<MTLComputePipelineState> copier = nil;
#endif
    struct Sending {
        id<MTLCommandBuffer> work;
        Clock::time_point at;
        // When the GPU was done with it. Metal's own times mean nothing in the simulator.
        std::shared_ptr<std::atomic<Clock::time_point>> ended;
    };
    // Sendings, oldest first, that the GPU wasn't seen to be done with, and how many there were in all.
    std::deque<Sending> under_way;
    uint64_t sent = 0;
    // When the GPU was done with the last one, and how long it was at it.
    Clock::time_point ended;
    Clock::duration took{};
    // Entered by each sending until the GPU is done with it.
    dispatch_group_t working = dispatch_group_create();
    bool held = false;
    std::vector<Object> objects{Object{}};
    std::vector<DeviceHandle> free_handles;
    struct StagingBlock {
        id<MTLBuffer> buffer;
        uint64_t used_in = 0, next = 0;
    };
    std::vector<StagingBlock> stages;
    uint32_t errors = 0;
    std::string first_error;
    // What the GPU failed since the last report.
    std::string failure;

    Object& at(DeviceHandle h);
    Object& use(DeviceHandle h);
    DeviceHandle add(Object o);
    id<MTLCommandBuffer> commands();
    id<MTLBlitCommandEncoder> blitter();
    id<MTLComputeCommandEncoder> computer();
    void end_copies();
    std::pair<id<MTLBuffer>, uint64_t> stage(std::span<const std::byte> bytes);
    void copy_into(id<MTLBuffer> from, uint64_t start, id<MTLBuffer> to, uint64_t at, uint64_t size);
#if TARGET_OS_OSX
    void copy_bytes(id<MTLBuffer> from, uint64_t start, id<MTLBuffer> to, uint64_t at, uint64_t size);
#endif
    id<MTLFunction> function(const StageCode& stage, std::string& error);
    bool make_pipeline(const PipelineInfo& info, Object& o, std::string& error);
    bool make_draw(const PipelineInfo& info, const std::vector<id<MTLFunction>>& functions, Object& o, std::string& error);
    bool make_dispatch(const PipelineInfo& info, id<MTLFunction> function, Object& o, std::string& error);
    void draw(const Call& call, const Object& pipe);
    void dispatch(const Call& call, const Object& pipe);
    bool done(uint64_t sending) const { return sending + under_way.size() <= sent; }
    void commit();
    void collect(bool wait);
    Clock::duration left() const;
    bool report(std::string* error);
    bool finish(std::string* error);
};

Object& MetalDevice::Impl::at(DeviceHandle h) {
    DV_CHECK(h < objects.size(), "no Metal resource %u", h);
    return objects[h];
}

// The resource, for work that goes to the GPU with the next sending.
Object& MetalDevice::Impl::use(DeviceHandle h) {
    Object& o = at(h);
    o.used_in = sent + 1;
    return o;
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

std::pair<id<MTLBuffer>, uint64_t> MetalDevice::Impl::stage(std::span<const std::byte> bytes) {
    constexpr uint64_t alignment = 256;
    const uint64_t needed = align_up(bytes.size(), alignment);
    StagingBlock* chosen = nullptr;
    for (StagingBlock& s : stages) {
        if (s.used_in == sent + 1 && needed <= kStagingBlockBytes - s.next) {
            chosen = &s;
            break;
        }
    }
    if (!chosen) {
        collect(false);
        for (StagingBlock& s : stages) {
            if (done(s.used_in)) {
                s.next = 0;
                chosen = &s;
                break;
            }
        }
    }
    if (!chosen) {
        id<MTLBuffer> buffer = [device newBufferWithLength:kStagingBlockBytes options:kShared];
        DV_CHECK(buffer, "no Metal staging memory");
        stages.push_back({buffer});
        chosen = &stages.back();
    }
    const uint64_t at = chosen->next;
    std::memcpy(static_cast<std::byte*>(chosen->buffer.contents) + at, bytes.data(), bytes.size());
    chosen->next += needed;
    chosen->used_in = sent + 1;
    return {chosen->buffer, at};
}

// Copies `size` bytes from `from` into `to` at `at`.
void MetalDevice::Impl::copy_into(id<MTLBuffer> from, uint64_t start, id<MTLBuffer> to, uint64_t at, uint64_t size) {
#if TARGET_OS_OSX
    if (at % kWord || size % kWord) {
        copy_bytes(from, start, to, at, size);
        return;
    }
#endif
    [blitter() copyFromBuffer:from sourceOffset:start toBuffer:to destinationOffset:at size:size];
}

#if TARGET_OS_OSX
void MetalDevice::Impl::copy_bytes(id<MTLBuffer> from, uint64_t start, id<MTLBuffer> to, uint64_t at, uint64_t size) {
    DV_CHECK(size <= UINT32_MAX, "a byte copy of %llu bytes", (unsigned long long)size);
    if (!copier) {
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@(kCopyBytesSource) options:nil error:&error];
        id<MTLFunction> kernel = [library newFunctionWithName:@"copy_bytes"];
        if (kernel) copier = [device newComputePipelineStateWithFunction:kernel error:&error];
        DV_CHECK(copier, "the byte copy kernel did not build: %s", described(error, "no kernel").c_str());
    }
    id<MTLComputeCommandEncoder> c = computer();
    CopyRange range{at, uint32_t(size)};
    [c setComputePipelineState:copier];
    [c setBuffer:from offset:start atIndex:0];
    [c setBuffer:to offset:0 atIndex:1];
    [c setBytes:&range length:sizeof(range) atIndex:2];
    [c dispatchThreadgroups:MTLSizeMake((size + kCopyBytesGroup - 1) / kCopyBytesGroup, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(kCopyBytesGroup, 1, 1)];
}
#endif

// One stage's function: its entry point's Metal source, compiled with fast math off.
id<MTLFunction> MetalDevice::Impl::function(const StageCode& stage, std::string& error) {
    NSString* source = [[NSString alloc] initWithBytes:stage.code.data() length:stage.code.size() encoding:NSUTF8StringEncoding];
    NSError* failure = nil;
    id<MTLLibrary> library = source ? [device newLibraryWithSource:source options:compile error:&failure] : nil;
    if (!library) {
        error = "the Metal source of " + stage.entry + " did not compile: " + described(failure, "not UTF-8");
        return nil;
    }
    id<MTLFunction> f = [library newFunctionWithName:@(stage.entry.c_str())];
    if (!f) error = "the Metal source has no function " + stage.entry;
    return f;
}

bool MetalDevice::Impl::make_pipeline(const PipelineInfo& info, Object& o, std::string& error) {
    std::vector<id<MTLFunction>> functions;
    for (const StageCode& stage : info.stages) {
        id<MTLFunction> f = function(stage, error);
        if (!f) return false;
        functions.push_back(f);
    }
    if (!info.state->is_compute()) return make_draw(info, functions, o, error);
    if (functions.size() != 1) {
        error = "a compute pipeline has one stage";
        return false;
    }
    return make_dispatch(info, functions[0], o, error);
}

bool MetalDevice::Impl::make_draw(const PipelineInfo& info, const std::vector<id<MTLFunction>>& functions, Object& o, std::string& error) {
    const Pipeline& state = *info.state;
    MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
    for (size_t i = 0; i < functions.size(); ++i) {
        if (info.stages[i].stage == Stage::Vertex) d.vertexFunction = functions[i];
        if (info.stages[i].stage == Stage::Fragment) d.fragmentFunction = functions[i];
    }
    if (!d.vertexFunction || !d.fragmentFunction) {
        error = "a render pipeline needs a vertex and a fragment stage";
        return false;
    }
    for (size_t i = 0; i < info.colors.size(); ++i) {
        d.colorAttachments[i].pixelFormat = mtl_format(info.colors[i]);
        set_blend(d.colorAttachments[i], state.blend);
    }
    if (info.has_depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    NSError* failure = nil;
    o.draw = [device newRenderPipelineStateWithDescriptor:d error:&failure];
    if (!o.draw) {
        error = "the render pipeline did not build: " + described(failure, "no reason given");
        return false;
    }
    MTLDepthStencilDescriptor* ds = [MTLDepthStencilDescriptor new];
    bool test = info.has_depth && state.depth != Depth::Off;
    ds.depthCompareFunction = test ? MTLCompareFunctionLessEqual : MTLCompareFunctionAlways;
    ds.depthWriteEnabled = info.has_depth && state.depth == Depth::TestWrite;
    o.depth = [device newDepthStencilStateWithDescriptor:ds];
    o.primitive = mtl_primitive(state.topology);
    o.cull = mtl_cull(state.cull);
    return true;
}

bool MetalDevice::Impl::make_dispatch(const PipelineInfo& info, id<MTLFunction> function, Object& o, std::string& error) {
    const EntryPoint* entry = find_entry(*info.shader, info.state->compute);
    if (!entry) {
        error = "the shader has no compute entry point " + info.state->compute;
        return false;
    }
    NSError* failure = nil;
    o.dispatch = [device newComputePipelineStateWithFunction:function error:&failure];
    if (!o.dispatch) {
        error = "the compute pipeline did not build: " + described(failure, "no reason given");
        return false;
    }
    o.threads = MTLSizeMake(entry->threads[0], entry->threads[1], entry->threads[2]);
    if (o.threads.width * o.threads.height * o.threads.depth > o.dispatch.maxTotalThreadsPerThreadgroup) {
        error = "the compute entry point's thread group is larger than this GPU runs";
        return false;
    }
    return true;
}

void MetalDevice::Impl::draw(const Call& call, const Object& pipe) {
    DV_CHECK(render, "a draw outside a render pass");
    [render setRenderPipelineState:pipe.draw];
    [render setDepthStencilState:pipe.depth];
    [render setCullMode:pipe.cull];
    [render setFrontFacingWinding:kFrontFacing];
    for (const Binding& b : call.bindings) {
        const Object& r = use(b.resource);
        NSUInteger i = b.param->metal_index;
        switch (b.param->kind) {
        case ParamKind::Uniform:
        case ParamKind::Storage:
        case ParamKind::StorageRW:
            [render setVertexBuffer:r.buffer offset:b.offset atIndex:i];
            [render setFragmentBuffer:r.buffer offset:b.offset atIndex:i];
            break;
        case ParamKind::Texture:
        case ParamKind::StorageTexture:
            [render setVertexTexture:r.texture atIndex:i];
            [render setFragmentTexture:r.texture atIndex:i];
            break;
        case ParamKind::Sampler:
            [render setVertexSamplerState:r.sampler atIndex:i];
            [render setFragmentSamplerState:r.sampler atIndex:i];
            break;
        }
    }
    id<MTLBuffer> indirect = call.indirect ? use(call.indirect).buffer : nil;
    bool counted = call.counts[0] && call.counts[1];
    if (call.action == Action::DrawIndexed) {
        id<MTLBuffer> indices = use(call.indices).buffer;
        if (indirect)
            [render drawIndexedPrimitives:pipe.primitive
                                indexType:MTLIndexTypeUInt32
                              indexBuffer:indices
                        indexBufferOffset:0
                           indirectBuffer:indirect
                     indirectBufferOffset:call.indirect_offset];
        else if (counted)
            [render drawIndexedPrimitives:pipe.primitive
                               indexCount:call.counts[0]
                                indexType:MTLIndexTypeUInt32
                              indexBuffer:indices
                        indexBufferOffset:0
                            instanceCount:call.counts[1]];
        return;
    }
    if (indirect) [render drawPrimitives:pipe.primitive indirectBuffer:indirect indirectBufferOffset:call.indirect_offset];
    else if (counted) [render drawPrimitives:pipe.primitive vertexStart:0 vertexCount:call.counts[0] instanceCount:call.counts[1]];
}

void MetalDevice::Impl::dispatch(const Call& call, const Object& pipe) {
    id<MTLComputeCommandEncoder> c = computer();
    [c setComputePipelineState:pipe.dispatch];
    for (const Binding& b : call.bindings) {
        const Object& r = use(b.resource);
        NSUInteger i = b.param->metal_index;
        switch (b.param->kind) {
        case ParamKind::Uniform:
        case ParamKind::Storage:
        case ParamKind::StorageRW: [c setBuffer:r.buffer offset:b.offset atIndex:i]; break;
        case ParamKind::Texture:
        case ParamKind::StorageTexture: [c setTexture:r.texture atIndex:i]; break;
        case ParamKind::Sampler: [c setSamplerState:r.sampler atIndex:i]; break;
        }
    }
    if (call.indirect)
        [c dispatchThreadgroupsWithIndirectBuffer:use(call.indirect).buffer indirectBufferOffset:call.indirect_offset threadsPerThreadgroup:pipe.threads];
    else if (call.counts[0] && call.counts[1] && call.counts[2])
        [c dispatchThreadgroups:MTLSizeMake(call.counts[0], call.counts[1], call.counts[2]) threadsPerThreadgroup:pipe.threads];
}

// Sends what was recorded.
void MetalDevice::Impl::commit() {
    if (!cmd) return;
    DV_CHECK(!render, "submitted inside a render pass");
    end_copies();
    dispatch_group_t group = working;
    dispatch_group_enter(group);
    const auto done_at = std::make_shared<std::atomic<Clock::time_point>>();
    [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
        *done_at = Clock::now();
        dispatch_group_leave(group);
    }];
    [cmd commit];
    under_way.push_back({cmd, Clock::now(), done_at});
    ++sent;
    cmd = nil;
    std::erase_if(stages, [this](const StagingBlock& s) { return sent - s.used_in >= 120 && done(s.used_in); });
}

// Takes note of what the GPU is done with, after waiting for all of it if asked to.
void MetalDevice::Impl::collect(bool wait) {
    for (; !under_way.empty(); under_way.pop_front()) {
        const Sending& oldest = under_way.front();
        if (wait) [oldest.work waitUntilCompleted];
        if (oldest.work.status < MTLCommandBufferStatusCompleted) return;
        if (oldest.work.status != MTLCommandBufferStatusError) {
            const Clock::time_point heard = *oldest.ended, end = heard == Clock::time_point{} ? Clock::now() : heard;
            took = end - std::max(ended, oldest.at);
            ended = end;
            continue;
        }
        const std::string why = described(oldest.work.error, "a command buffer failed");
        if (errors++ == 0) first_error = why;
        if (failure.empty()) failure = why;
    }
}

// How long the GPU needs for what is under way if each takes as long as the last one did; less than nothing when that was wrong.
Clock::duration MetalDevice::Impl::left() const {
    if (under_way.empty()) return {};
    return took * int64_t(under_way.size()) - (Clock::now() - std::max(ended, under_way.front().at));
}

// False, saying why, when the GPU failed something since the last report.
bool MetalDevice::Impl::report(std::string* error) {
    const std::string why = std::exchange(failure, {});
    if (error && !why.empty()) *error = why;
    return why.empty();
}

bool MetalDevice::Impl::finish(std::string* error) {
    commit();
    collect(true);
    return report(error);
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
        impl->compile = msl_options();
        return std::unique_ptr<MetalDevice>(new MetalDevice(std::move(impl)));
    }
}

std::string MetalDevice::description() const { return impl_->device.name.UTF8String; }

uint32_t MetalDevice::errors() const { return impl_->errors; }

std::string MetalDevice::first_error() const { return impl_->first_error; }

void* MetalDevice::native_device() const { return (__bridge void*)impl_->device; }

DeviceHandle MetalDevice::adopt_texture(void* texture, const TextureInfo& info) {
    id<MTLTexture> t = (__bridge id<MTLTexture>)texture;
    MTLTextureUsage needed = mtl_usage(info.usage);
    bool fits = t && t.device == impl_->device && t.textureType == MTLTextureType2D && t.width == info.width && t.height == info.height &&
                t.pixelFormat == mtl_format(info.format) && (t.usage & needed) == needed;
    if (!fits) return kNoHandle;
    Object o;
    o.kind = ObjectKind::Texture;
    o.info = info;
    o.texture = t;
    return impl_->add(std::move(o));
}

uint32_t MetalDevice::features() const {
    uint32_t f = kFeatureCompute | kFeatureIndirect | kFeatureDepth | kFeaturePersistent;
    // Descriptions blend by default, and RGBA32Float blends where 32-bit floats filter (MoltenVK's format table).
    if (impl_->device.supports32BitFloatFiltering) f |= kFeatureFloat32Targets;
    return f;
}

Limits MetalDevice::limits() const {
    uint64_t largest = impl_->device.maxBufferLength;
    return {kMaxTextureSize, largest, largest, largest, {UINT32_MAX, UINT32_MAX, UINT32_MAX}};
}

uint64_t MetalDevice::binding_alignment() const {
#if TARGET_OS_SIMULATOR
    return kOtherBindingAlignment;
#else
    return [impl_->device supportsFamily:MTLGPUFamilyApple3] ? kAppleBindingAlignment : kOtherBindingAlignment;
#endif
}

DeviceHandle MetalDevice::create_buffer(const BufferInfo& info) {
    bool host = info.usage & kUseUpload;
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

// Metal compiles on any thread; only add() touches what drawing does.
std::function<DeviceHandle()> MetalDevice::compile_pipeline(const PipelineInfo& info, std::string* error) {
    Object o;
    o.kind = ObjectKind::Pipeline;
    std::string why;
    @autoreleasepool {
        if (impl_->make_pipeline(info, o, why)) return [&m = *impl_, o = std::move(o)] { return m.add(o); };
    }
    if (error) *error = why;
    return nullptr;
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
    if (o.buffer.storageMode == MTLStorageModeShared && m.done(o.used_in)) {
        std::memcpy(static_cast<std::byte*>(o.buffer.contents) + offset, bytes.data(), bytes.size());
        return;
    }
    @autoreleasepool {
        id<MTLBuffer> stage = nil;
        uint64_t start = 0;
        if (bytes.size() > kStagingBlockBytes) {
            stage = [m.device newBufferWithBytes:bytes.data() length:bytes.size() options:kShared];
        } else {
            auto staged = m.stage(bytes);
            stage = staged.first;
            start = staged.second;
        }
        m.copy_into(stage, start, m.use(buffer).buffer, offset, bytes.size());
    }
}

void MetalDevice::zero_buffer(DeviceHandle buffer) {
    Impl& m = *impl_;
    Object& o = m.use(buffer);
    DV_CHECK(o.kind == ObjectKind::Buffer, "zeroing a buffer that does not exist");
    [m.blitter() fillBuffer:o.buffer range:NSMakeRange(0, o.buffer.length) value:0];
}

void MetalDevice::copy_buffer(DeviceHandle from, DeviceHandle to, uint64_t offset, uint64_t bytes) {
    Impl& m = *impl_;
    DV_CHECK(offset + bytes <= std::min(m.at(from).bytes, m.at(to).bytes), "a copy outside a buffer");
    [m.blitter() copyFromBuffer:m.use(from).buffer sourceOffset:offset toBuffer:m.use(to).buffer destinationOffset:offset size:bytes];
}

void MetalDevice::write_rows(DeviceHandle texture, uint32_t first, std::span<const std::byte> pixels) {
    Impl& m = *impl_;
    Object& o = m.at(texture);
    uint64_t row = uint64_t(o.info.width) * bytes_per_pixel(o.info.format);
    DV_CHECK(o.kind == ObjectKind::Texture && pixels.size() % row == 0 && first + pixels.size() / row <= o.info.height, "a texture is written by whole rows, tightly packed");
    @autoreleasepool {
        id<MTLBuffer> stage = [m.device newBufferWithBytes:pixels.data() length:pixels.size() options:kShared];
        [m.blitter() copyFromBuffer:stage
                       sourceOffset:0
                  sourceBytesPerRow:row
                sourceBytesPerImage:0
                         sourceSize:MTLSizeMake(o.info.width, pixels.size() / row, 1)
                          toTexture:o.texture
                   destinationSlice:0
                   destinationLevel:0
                  destinationOrigin:MTLOriginMake(0, first, 0)];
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

void MetalDevice::execute(const Call& call) {
    Impl& m = *impl_;
    const Object& pipe = m.at(call.pipeline);
    DV_CHECK(pipe.kind == ObjectKind::Pipeline, "a call needs a pipeline");
    @autoreleasepool {
        if (call.action == Action::Dispatch) m.dispatch(call, pipe);
        else m.draw(call, pipe);
    }
}

void MetalDevice::hold(bool on) { impl_->held = on; }

bool MetalDevice::send(std::string* error) {
    Impl& m = *impl_;
    @autoreleasepool {
        m.commit();
        m.collect(false);
        // UIKit's transaction takes a drawable, and iPadOS lets the app leave the screen, once the work is scheduled.
        if (!m.under_way.empty()) [m.under_way.back().work waitUntilScheduled];
        return m.report(error);
    }
}

bool MetalDevice::busy(std::chrono::microseconds patience) {
    Impl& m = *impl_;
    m.collect(false);
    const Clock::duration left = m.left();
    if (left > patience) return true;
    if (left > Clock::duration::zero() && m.under_way.size() == 1) return false;
    dispatch_group_wait(m.working, dispatch_time(DISPATCH_TIME_NOW, std::chrono::nanoseconds(patience).count()));
    m.collect(false);
    return !m.under_way.empty();
}

bool MetalDevice::submit(std::string* error) {
    @autoreleasepool {
        return impl_->held || impl_->finish(error);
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
        if (!m.finish(nullptr)) return false;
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
        if (!m.finish(nullptr)) return false;
        const auto* data = static_cast<const std::byte*>(from.contents) + skip;
        out.assign(data, data + size);
    }
    return true;
}

} // namespace dv::render
