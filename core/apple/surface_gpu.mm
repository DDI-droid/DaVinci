#include "surface_gpu.hpp"

#include <utility>

#include "davinci/payloads.hpp"
#include "metal_device.hpp"

namespace dv::render {

namespace {

constexpr const char *kVertex = "video_vertex", *kStreamed = "video_fragment", *kUpright = "upright_fragment";

struct VideoData {
    float size[2], chroma_size[2];
    float kr, kb;
    uint32_t alpha;
    uint32_t pad;
};

// The matrix that the decoder names, also for a file that names none: BT.709's, BT.2020's, or else BT.601's, which NVENC writes.
void set_matrix(VideoData& data, CVPixelBufferRef picture) {
    const Retained<CFStringRef> matrix(static_cast<CFStringRef>(CVBufferCopyAttachment(picture, kCVImageBufferYCbCrMatrixKey, nullptr)));
    const auto is = [&](CFStringRef name) { return matrix && CFEqual(matrix.get(), name); };
    const bool bt709 = is(kCVImageBufferYCbCrMatrix_ITU_R_709_2), bt2020 = is(kCVImageBufferYCbCrMatrix_ITU_R_2020);
    data.kr = bt709 ? 0.2126f : bt2020 ? 0.2627f : 0.299f;
    data.kb = bt709 ? 0.0722f : bt2020 ? 0.0593f : 0.114f;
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

SurfaceGpu::SurfaceGpu(id<MTLDevice> d, Shader record, NSString* vertex, NSString* streamed, NSString* upright)
    : device(d), queue([d newCommandQueue]), record_(std::move(record)), vertex_(vertex) {
    streamed_.source = streamed;
    streamed_.entry = kStreamed;
    upright_.source = upright;
    upright_.entry = kUpright;
    MTLSamplerDescriptor* linear = [MTLSamplerDescriptor new];
    linear.minFilter = linear.magFilter = MTLSamplerMinMagFilterLinear;
    between_ = [d newSamplerStateWithDescriptor:linear];
}

id<MTLFunction> SurfaceGpu::function(NSString* source, const char* name) const {
    return [[device newLibraryWithSource:source options:msl_options() error:nil] newFunctionWithName:@(name)];
}

id<MTLRenderPipelineState> SurfaceGpu::state(Pass& pass) {
    std::call_once(pass.compiled, [&] {
        MTLRenderPipelineDescriptor* pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = function(vertex_, kVertex);
        pipeline.fragmentFunction = function(pass.source, pass.entry);
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB;
        if (pipeline.vertexFunction && pipeline.fragmentFunction) pass.state = [device newRenderPipelineStateWithDescriptor:pipeline error:nil];
    });
    return pass.state;
}

NSUInteger SurfaceGpu::place(const char* parameter) const {
    const Param* p = find_param(record_, parameter);
    return p ? p->metal_index : 0;
}

bool SurfaceGpu::draw(id<MTLCommandBuffer> commands, id<MTLTexture> into, CVPixelBufferRef picture, bool alpha, std::span<const SquareData> squares, Planes& planes) {
    return draw_with(streamed_, commands, into, picture, alpha, squares, nullptr, planes);
}

bool SurfaceGpu::draw_upright(id<MTLCommandBuffer> commands, id<MTLTexture> into, CVPixelBufferRef picture, const UprightData& upright, Planes& planes) {
    const SquareData whole{0, 0, uint32_t(into.width), uint32_t(into.height)};
    return draw_with(upright_, commands, into, picture, false, {&whole, 1}, &upright, planes);
}

bool SurfaceGpu::draw_with(Pass& pipeline, id<MTLCommandBuffer> commands, id<MTLTexture> into, CVPixelBufferRef picture, bool alpha, std::span<const SquareData> squares,
                           const UprightData* upright, Planes& planes) {
    id<MTLRenderPipelineState> drawing = state(pipeline);
    const bool ten_bits = CVPixelBufferGetPixelFormatType(picture) == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    id<MTLTexture> luma = planes.plane(picture, 0, ten_bits ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm);
    id<MTLTexture> chroma = planes.plane(picture, 1, ten_bits ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm);
    id<MTLTexture> alphas = alpha ? planes.plane(picture, 2, MTLPixelFormatR8Unorm) : luma;
    if (!drawing || !luma || !chroma || !alphas) return false;
    VideoData data{{float(into.width), float(into.height)}, {float(chroma.width), float(chroma.height)}, 0, 0, alpha, 0};
    set_matrix(data, picture);
    id<MTLBuffer> places = [device newBufferWithBytes:squares.data() length:squares.size_bytes() options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor* target = [MTLRenderPassDescriptor renderPassDescriptor];
    target.colorAttachments[0].texture = into;
    target.colorAttachments[0].loadAction = upright ? MTLLoadActionDontCare : MTLLoadActionLoad;
    target.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> pass = [commands renderCommandEncoderWithDescriptor:target];
    [pass setRenderPipelineState:drawing];
    [pass setVertexBuffer:places offset:0 atIndex:place("squares")];
    [pass setVertexBytes:&data length:sizeof(data) atIndex:place("video")];
    [pass setFragmentBytes:&data length:sizeof(data) atIndex:place("video")];
    if (upright) [pass setFragmentBytes:upright length:sizeof(*upright) atIndex:place("upright")];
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
    NSString *vertex = source(kVertex), *streamed = source(kStreamed), *upright = source(kUpright);
    if (!vertex || !streamed || !upright) return nullptr;
    return std::make_shared<SurfaceGpu>((__bridge id<MTLDevice>)device, std::move(*record), vertex, streamed, upright);
}

} // namespace dv::render
