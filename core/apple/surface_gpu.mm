#include "surface_gpu.hpp"

#include <utility>

#include "davinci/payloads.hpp"
#include "metal_device.hpp"

namespace dv::render {

namespace {

constexpr const char *kVertex = "video_vertex", *kStreamed = "video_fragment";

struct VideoData {
    float size[2], chroma_size[2];
    float kr, kb;
    uint32_t alpha;
    uint32_t pad;
};

// What a video says of its own matrix: BT.709's, or else BT.601's, which NVENC writes.
void set_matrix(VideoData& data, CVPixelBufferRef picture) {
    const Retained<CFStringRef> matrix(static_cast<CFStringRef>(CVBufferCopyAttachment(picture, kCVImageBufferYCbCrMatrixKey, nullptr)));
    const bool bt709 = matrix && CFEqual(matrix.get(), kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    data.kr = bt709 ? 0.2126f : 0.299f;
    data.kb = bt709 ? 0.0722f : 0.114f;
}

} // namespace

Planes::Planes(id<MTLDevice> device) {
    CVMetalTextureCacheRef made = nullptr;
    CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr, &made);
    cache_.reset(made);
}

id<MTLTexture> Planes::plane(CVPixelBufferRef picture, size_t index, MTLPixelFormat format) {
    CVMetalTextureRef made = nullptr;
    CVMetalTextureCacheCreateTextureFromImage(nullptr, cache_.get(), picture, nullptr, format, CVPixelBufferGetWidthOfPlane(picture, index),
                                              CVPixelBufferGetHeightOfPlane(picture, index), index, &made);
    if (!made) return nil;
    held_.emplace_back(made);
    return CVMetalTextureGetTexture(made);
}

SurfaceGpu::SurfaceGpu(id<MTLDevice> d, Shader record, NSString* vertex, NSString* streamed)
    : device(d), queue([d newCommandQueue]), record_(std::move(record)), vertex_(vertex), streamed_(streamed) {
    MTLSamplerDescriptor* linear = [MTLSamplerDescriptor new];
    linear.minFilter = linear.magFilter = MTLSamplerMinMagFilterLinear;
    between_ = [d newSamplerStateWithDescriptor:linear];
}

id<MTLFunction> SurfaceGpu::function(NSString* source, const char* name) const {
    return [[device newLibraryWithSource:source options:msl_options() error:nil] newFunctionWithName:@(name)];
}

id<MTLRenderPipelineState> SurfaceGpu::state() {
    std::call_once(compiled_, [&] {
        MTLRenderPipelineDescriptor* pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = function(vertex_, kVertex);
        pipeline.fragmentFunction = function(streamed_, kStreamed);
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB;
        if (pipeline.vertexFunction && pipeline.fragmentFunction) state_ = [device newRenderPipelineStateWithDescriptor:pipeline error:nil];
    });
    return state_;
}

NSUInteger SurfaceGpu::place(const char* parameter) const {
    const Param* p = find_param(record_, parameter);
    return p ? p->metal_index : 0;
}

bool SurfaceGpu::draw(id<MTLCommandBuffer> commands, id<MTLTexture> into, CVPixelBufferRef picture, bool alpha, std::span<const SquareData> squares, Planes& planes) {
    id<MTLRenderPipelineState> drawing = state();
    id<MTLTexture> luma = planes.plane(picture, 0, MTLPixelFormatR8Unorm), chroma = planes.plane(picture, 1, MTLPixelFormatRG8Unorm);
    id<MTLTexture> alphas = alpha ? planes.plane(picture, 2, MTLPixelFormatR8Unorm) : luma;
    if (!drawing || !luma || !chroma || !alphas) return false;
    VideoData data{{float(into.width), float(into.height)}, {float(chroma.width), float(chroma.height)}, 0, 0, alpha, 0};
    set_matrix(data, picture);
    id<MTLBuffer> places = [device newBufferWithBytes:squares.data() length:squares.size_bytes() options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor* target = [MTLRenderPassDescriptor renderPassDescriptor];
    target.colorAttachments[0].texture = into;
    target.colorAttachments[0].loadAction = MTLLoadActionLoad;
    target.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> pass = [commands renderCommandEncoderWithDescriptor:target];
    [pass setRenderPipelineState:drawing];
    [pass setVertexBuffer:places offset:0 atIndex:place("squares")];
    [pass setVertexBytes:&data length:sizeof(data) atIndex:place("video")];
    [pass setFragmentBytes:&data length:sizeof(data) atIndex:place("video")];
    [pass setFragmentTexture:luma atIndex:place("luma")];
    [pass setFragmentTexture:chroma atIndex:place("chroma")];
    [pass setFragmentTexture:alphas atIndex:place("alphas")];
    [pass setFragmentSamplerState:between_ atIndex:place("between")];
    [pass drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:squares.size()];
    [pass endEncoding];
    return true;
}

std::shared_ptr<SurfaceGpu> open_surface_gpu(void* device, World& w, Hash128 video) {
    std::optional<Shader> record = get_shader(w, video);
    if (!record) return nullptr;
    const auto source = [&](const char* name) -> NSString* {
        const EntryPoint* entry = find_entry(*record, name);
        const PayloadBytes* code = entry ? w.payloads().fetch(entry->msl, w.step_number()) : nullptr;
        return code ? [[NSString alloc] initWithBytes:code->data() length:code->size() encoding:NSUTF8StringEncoding] : nil;
    };
    NSString *vertex = source(kVertex), *streamed = source(kStreamed);
    if (!vertex || !streamed) return nullptr;
    return std::make_shared<SurfaceGpu>((__bridge id<MTLDevice>)device, std::move(*record), vertex, streamed);
}

} // namespace dv::render
