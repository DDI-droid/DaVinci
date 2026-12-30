#include "surface_textures.hpp"

#import <Metal/Metal.h>

#include <chrono>
#include <mutex>
#include <utility>
#include <vector>

#include "surface_gpu.hpp"
#include "video_decoder.hpp"

namespace dv::render {

using namespace surface;

namespace {

using Clock = std::chrono::steady_clock;

using Unit = VideoDecoder::Bytes;

constexpr uint32_t kLengthBytes = 4;
constexpr int kFirstSet = 32, kLastSet = 34;

int kind(Unit unit) { return int(unit[0]) >> 1 & 63; }

// HEVC's units, which each start with the bytes 0, 0, 1 and end without zeros.
std::vector<Unit> units_of(Unit hevc) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 <= hevc.size(); ++i)
        if (hevc[i] == std::byte(0) && hevc[i + 1] == std::byte(0) && hevc[i + 2] == std::byte(1)) starts.push_back(i += 3);
    std::vector<Unit> units;
    for (size_t k = 0; k < starts.size(); ++k) {
        size_t end = k + 1 < starts.size() ? starts[k + 1] - 3 : hevc.size();
        while (end > starts[k] && hevc[end - 1] == std::byte(0)) --end;
        if (end > starts[k]) units.push_back(hevc.subspan(starts[k], end - starts[k]));
    }
    return units;
}

// The same unit as VideoToolbox takes it, behind its length.
void add(std::vector<std::byte>& picture, Unit unit) {
    for (int shift = 24; shift >= 0; shift -= 8) picture.push_back(std::byte(unit.size() >> shift));
    picture.insert(picture.end(), unit.begin(), unit.end());
}

// A stream's picture; the same parameter sets come before each that needs no other, and the open decoder goes on with it. After one that can't be decoded only such a one can follow.
Retained<CVPixelBufferRef> decode(VideoDecoder& decoder, const Video& video) {
    std::vector<Unit> sets;
    std::vector<std::byte> picture;
    for (const Unit unit : units_of(video.hevc)) {
        if (kind(unit) >= kFirstSet && kind(unit) <= kLastSet) sets.push_back(unit);
        else add(picture, unit);
    }
    if (!sets.empty() && decoder.open(video::Codec::Hevc, sets, kLengthBytes) != noErr) return nullptr;
    Retained<CVPixelBufferRef> decoded = decoder.decode(picture);
    if (!decoded) decoder.close();
    return decoded;
}

} // namespace

struct SurfaceTextures::Impl {
    explicit Impl(std::shared_ptr<SurfaceGpu> g) : gpu(std::move(g)), planes(gpu->device) {}

    struct Sheet {
        id<MTLTexture> texture;
        // The last picture it was whole for.
        uint64_t picture = 0;
    };

    Sheet* next();
    id<MTLCommandBuffer> commands();
    bool draw_video(const Surface& s, const std::vector<uint32_t>& squares, CVPixelBufferRef decoded);
    void copy_the_rest();

    const std::shared_ptr<SurfaceGpu> gpu;
    Planes planes;
    VideoDecoder decoder;

    // The media thread's: the surface, the picture it draws, and which picture last changed each square.
    Surface surface;
    uint64_t picture = 0;
    std::vector<uint64_t> changed;
    std::vector<std::shared_ptr<Sheet>> sheets;
    std::shared_ptr<Sheet> drawing, newest;
    id<MTLCommandBuffer> buffer = nil;
    std::optional<Clock::time_point> video_came;
    Clock::time_point last_video;

    std::mutex mutex;
    // The last is what the frame before showed, which the GPU may still be drawing.
    std::shared_ptr<Sheet> ready, taken, leaving;
    Shown ready_as;
    Work work;
};

// A texture neither shown nor about to be: three are enough while the renderer takes each picture before the next.
SurfaceTextures::Impl::Sheet* SurfaceTextures::Impl::next() {
    if (drawing) return drawing.get();
    {
        const std::lock_guard lock(mutex);
        for (const auto& sheet : sheets)
            if (sheet != ready && sheet != taken && sheet != leaving) drawing = sheet;
    }
    if (drawing) return drawing.get();
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB
                                                                                 width:surface.width
                                                                                height:surface.height
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [gpu->device newTextureWithDescriptor:d];
    if (!texture) return nullptr;
    drawing = sheets.emplace_back(std::make_shared<Sheet>(Sheet{texture}));
    return drawing.get();
}

id<MTLCommandBuffer> SurfaceTextures::Impl::commands() {
    if (!buffer) buffer = [gpu->queue commandBuffer];
    return buffer;
}

bool SurfaceTextures::Impl::draw_video(const Surface& s, const std::vector<uint32_t>& squares, CVPixelBufferRef decoded) {
    if (squares.empty() || CVPixelBufferGetWidth(decoded) < s.width || CVPixelBufferGetHeight(decoded) < s.height) return false;
    Sheet* sheet = next();
    if (!sheet) return false;
    std::vector<SquareData> areas;
    for (uint32_t i : squares) {
        const Area a = square_area(s.width, s.height, i);
        areas.push_back({a.x, a.y, a.width, a.height});
    }
    if (!gpu->draw(commands(), sheet->texture, decoded, s.alpha, areas, planes)) return false;
    for (uint32_t i : squares) changed[i] = picture;
    return true;
}

// The squares this picture leaves as they are, which this texture has from an earlier one than the last.
void SurfaceTextures::Impl::copy_the_rest() {
    id<MTLBlitCommandEncoder> copy = nil;
    for (uint32_t i = 0; i < changed.size(); ++i) {
        if (changed[i] <= drawing->picture || changed[i] == picture) continue;
        if (!copy) copy = [commands() blitCommandEncoder];
        const Area a = square_area(surface.width, surface.height, i);
        const MTLOrigin at = MTLOriginMake(a.x, a.y, 0);
        [copy copyFromTexture:newest->texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:at
                   sourceSize:MTLSizeMake(a.width, a.height, 1)
                    toTexture:drawing->texture
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:at];
    }
    [copy endEncoding];
}

SurfaceTextures::SurfaceTextures(std::shared_ptr<SurfaceGpu> gpu) : impl_(std::make_unique<Impl>(std::move(gpu))) {}
SurfaceTextures::~SurfaceTextures() = default;

void SurfaceTextures::begin(const Surface& s) {
    Impl& m = *impl_;
    if (s.width != m.surface.width || s.height != m.surface.height) m.sheets.clear();
    m.surface = s;
    ++m.picture;
    m.changed.assign(square_count(s.width, s.height), 0);
    m.drawing = m.newest = nullptr;
    m.buffer = nil;
    m.planes.let_go();
    m.video_came.reset();
}

bool SurfaceTextures::draw(const Surface& s, std::span<const Square> squares) {
    Impl& m = *impl_;
    @autoreleasepool {
        size_t size = 0;
        for (const Square& q : squares) {
            const Area a = square_area(s.width, s.height, q.index);
            size += size_t(a.width) * a.height * kPixelBytes;
        }
        Impl::Sheet* sheet = m.next();
        id<MTLBuffer> pixels = size ? [m.gpu->device newBufferWithLength:size options:MTLResourceStorageModeShared] : nil;
        if (!sheet || !pixels) return false;
        size_t at = 0;
        id<MTLBlitCommandEncoder> copy = [m.commands() blitCommandEncoder];
        bool good = true;
        for (const Square& q : squares) {
            const Area a = square_area(s.width, s.height, q.index);
            const size_t row = size_t(a.width) * kPixelBytes, bytes = row * a.height;
            good = good && unpack(q.packed, a.width, a.height, static_cast<uint8_t*>(pixels.contents) + at, row);
            [copy copyFromBuffer:pixels
                       sourceOffset:at
                  sourceBytesPerRow:row
                sourceBytesPerImage:bytes
                         sourceSize:MTLSizeMake(a.width, a.height, 1)
                          toTexture:sheet->texture
                   destinationSlice:0
                   destinationLevel:0
                  destinationOrigin:MTLOriginMake(a.x, a.y, 0)];
            m.changed[q.index] = m.picture;
            at += bytes;
        }
        [copy endEncoding];
        return good;
    }
}

bool SurfaceTextures::draw(const Surface& s, const Video& video) {
    Impl& m = *impl_;
    // One that builds on others lacks them once the decoder was closed, which is no failure.
    if (video.after && !m.decoder.is_open()) return false;
    if (!m.video_came) m.video_came = Clock::now();
    @autoreleasepool {
        const Retained<CVPixelBufferRef> decoded = decode(m.decoder, video);
        const bool drawn = decoded && m.draw_video(s, video.squares, decoded.get());
        m.last_video = Clock::now();
        const std::lock_guard lock(m.mutex);
        m.work.failed = !drawn;
        return drawn;
    }
}

bool SurfaceTextures::show(const Head& head) {
    Impl& m = *impl_;
    @autoreleasepool {
        m.copy_the_rest();
        id<MTLCommandBuffer> all = std::exchange(m.buffer, nil);
        [all commit];
        [all waitUntilCompleted];
        const bool done = all.status == MTLCommandBufferStatusCompleted;
        m.planes.let_go();
        if (!done) return false;
    }
    m.drawing->picture = m.picture++;
    m.newest = std::exchange(m.drawing, nullptr);
    const std::lock_guard lock(m.mutex);
    m.ready = m.newest;
    m.ready_as = {(__bridge void*)m.ready->texture, head.surface, head.step};
    ++m.work.pictures;
    if (const auto came = std::exchange(m.video_came, std::nullopt)) {
        ++m.work.videos;
        m.work.video_ms += std::chrono::duration<double, std::milli>(Clock::now() - *came).count();
    }
    return true;
}

void SurfaceTextures::close_decoder(Clock::duration idle) {
    if (Clock::now() - impl_->last_video >= idle) impl_->decoder.close();
}

std::optional<SurfaceTextures::Shown> SurfaceTextures::take() {
    Impl& m = *impl_;
    const std::lock_guard lock(m.mutex);
    m.leaving = nullptr;
    if (!m.ready) return std::nullopt;
    m.leaving = std::exchange(m.taken, std::exchange(m.ready, nullptr));
    return m.ready_as;
}

SurfaceTextures::Work SurfaceTextures::work() {
    const std::lock_guard lock(impl_->mutex);
    return std::exchange(impl_->work, Work{.failed = impl_->work.failed});
}

} // namespace dv::render
