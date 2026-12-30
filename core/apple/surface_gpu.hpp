#pragma once
#import <CoreVideo/CVMetalTextureCache.h>
#import <Metal/Metal.h>

#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "davinci/render/shader.hpp"
#include "surface_textures.hpp"
#include "video_decoder.hpp"

namespace dv::render {

// As video.slang lays them out.
struct SquareData {
    uint32_t x, y, width, height;
};

// A video's planes as textures that the GPU reads where the decoder wrote them; for one thread.
class Planes {
public:
    explicit Planes(id<MTLDevice> device);
    // Held until all are let go, once the GPU has read them.
    id<MTLTexture> plane(CVPixelBufferRef picture, size_t index, MTLPixelFormat format);
    void let_go() { held_.clear(); }

private:
    Retained<CVMetalTextureCacheRef> cache_;
    std::vector<Retained<CVMetalTextureRef>> held_;
};

// What videos are drawn into textures with, beside the renderer: a queue of their own, and the node's shader.
class SurfaceGpu {
public:
    SurfaceGpu(id<MTLDevice> d, Shader record, NSString* vertex, NSString* streamed);

    // Squares of a stream's picture into the same places of a texture.
    bool draw(id<MTLCommandBuffer> commands, id<MTLTexture> into, CVPixelBufferRef picture, bool alpha, std::span<const SquareData> squares, Planes& planes);

    const id<MTLDevice> device;
    const id<MTLCommandQueue> queue;

private:
    // Compiled for the first video, by the thread that decodes it.
    id<MTLRenderPipelineState> state();
    id<MTLFunction> function(NSString* source, const char* name) const;
    // Where the shader has a parameter, in Metal's table for its kind.
    NSUInteger place(const char* parameter) const;

    const Shader record_;
    NSString *const vertex_, *const streamed_;
    std::once_flag compiled_;
    id<MTLRenderPipelineState> state_ = nil;
    id<MTLSamplerState> between_;
};

} // namespace dv::render
