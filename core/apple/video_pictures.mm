#include "video_pictures.hpp"

#import <Metal/Metal.h>

#include <pthread/qos.h>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "metal_device.hpp"
#include "surface_gpu.hpp"
#include "video_decoder.hpp"

namespace dv::render {

namespace {

// One upright picture. Its texture is used again once nobody holds it.
struct Sheet final : DecodedPicture {
    explicit Sheet(id<MTLTexture> t) : pixels(t) {}
    DeviceHandle texture(Device& device) const override {
        return static_cast<MetalDevice&>(device).adopt_texture((__bridge void*)pixels, {uint32_t(pixels.width), uint32_t(pixels.height), Format::RGBA8Srgb, kUseSampled});
    }
    const id<MTLTexture> pixels;
};

// From the upright picture's pixels to the file's, and from its linear colours to the board's.
UprightData upright(const video::File& file, const VideoDecoder& open) {
    const float w = float(file.width), h = float(file.height);
    const Vec4 x[] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {-1, 0, w, 0}, {0, -1, w, 0}}, y[] = {{0, 1, 0, 0}, {-1, 0, h, 0}, {0, -1, h, 0}, {1, 0, 0, 0}};
    const Mat3 to_board = conversion(open.in_bt2020() ? kBt2020 : kSrgb, kDisplayP3);
    const auto row = [&](int i) { return Vec4{float(to_board.m[i][0]), float(to_board.m[i][1]), float(to_board.m[i][2]), 0}; };
    return {.x = x[file.turns], .y = y[file.turns], .red = row(0), .green = row(1), .blue = row(2), .curve = open.curve()};
}

class VideoPictures final : public PictureDecoder {
public:
    explicit VideoPictures(std::shared_ptr<SurfaceGpu> gpu) : gpu_(std::move(gpu)), planes_(gpu_->device) {}

    Opened open(const video::File& file, std::span<const std::byte> bytes) override {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
        file_ = &file;
        bytes_ = bytes;
        decoder_.close();
        const std::vector<VideoDecoder::Bytes> sets(file.sets.begin(), file.sets.end());
        const OSStatus opened = decoder_.open(file.codec, sets, file.length_bytes);
        // What the system gives when its decoders are all in use.
        if (opened == kVTVideoDecoderNotAvailableNowErr || opened == kVTVideoDecoderMalfunctionErr) return Opened::TooMany;
        if (opened != noErr) return Opened::No;
        upright_ = upright(file, decoder_);
        return Opened::Yes;
    }

    std::shared_ptr<const DecodedPicture> decode(size_t picture, std::optional<uint32_t> halvings) override {
        const video::Picture& p = file_->pictures[picture];
        @autoreleasepool {
            const Retained<CVPixelBufferRef> decoded = decoder_.decode(bytes_.subspan(size_t(p.at), p.bytes), halvings.has_value());
            return decoded ? drawn(decoded.get(), *halvings) : nullptr;
        }
    }

private:
    std::shared_ptr<const DecodedPicture> drawn(CVPixelBufferRef decoded, uint32_t halvings) {
        const bool turned = file_->turns % 2;
        const uint32_t width = turned ? file_->height : file_->width, height = turned ? file_->width : file_->height;
        const std::shared_ptr<Sheet> sheet = free_sheet(halved(width, halvings), halved(height, halvings));
        if (!sheet) return nullptr;
        UprightData upright = upright_;
        upright.side = 1u << halvings;
        for (Vec4* place : {&upright.x, &upright.y}) {
            place->x *= float(width) / float(sheet->pixels.width);
            place->y *= float(height) / float(sheet->pixels.height);
        }
        id<MTLCommandBuffer> commands = [gpu_->queue commandBuffer];
        const bool good = gpu_->draw_upright(commands, sheet->pixels, decoded, upright, planes_);
        if (good) {
            [commands commit];
            [commands waitUntilCompleted];
        }
        planes_.let_go();
        return good && commands.status == MTLCommandBufferStatusCompleted ? sheet : nullptr;
    }

    std::shared_ptr<Sheet> free_sheet(uint32_t width, uint32_t height) {
        const auto unused = [](const auto& s) { return s.use_count() == 1; };
        std::erase_if(sheets_, [&](const auto& s) { return unused(s) && (s->pixels.width != width || s->pixels.height != height); });
        if (const auto free = std::ranges::find_if(sheets_, unused); free != sheets_.end()) return *free;
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB
                                                                                     width:width
                                                                                    height:height
                                                                                 mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> texture = [gpu_->device newTextureWithDescriptor:d];
        return texture ? sheets_.emplace_back(std::make_shared<Sheet>(texture)) : nullptr;
    }

    const std::shared_ptr<SurfaceGpu> gpu_;
    Planes planes_;
    VideoDecoder decoder_;
    const video::File* file_ = nullptr;
    std::span<const std::byte> bytes_;
    UprightData upright_{};
    std::vector<std::shared_ptr<Sheet>> sheets_;
};

} // namespace

std::unique_ptr<PictureDecoder> video_pictures(std::shared_ptr<SurfaceGpu> gpu) { return std::make_unique<VideoPictures>(std::move(gpu)); }

} // namespace dv::render
