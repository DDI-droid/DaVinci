#pragma once
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

#include "davinci/lib/video_file.hpp"

namespace dv::render {

struct CfRelease {
    void operator()(const void* it) const { CFRelease(it); }
};
// An object of Apple's C libraries, released with this.
template <class Ref> using Retained = std::unique_ptr<std::remove_pointer_t<Ref>, CfRelease>;

// Whether this device's hardware decodes HEVC, or HEVC with an alpha layer.
bool hardware_decodes_hevc(bool alpha);

// How a video's signal stands for light; the last two are HDR, which goes beyond white.
enum class LightCurve : uint32_t { Srgb, Hlg, Pq };

// One video, a stream's or a file's, decoded by VideoToolbox on the thread that asks.
class VideoDecoder {
public:
    using Bytes = std::span<const std::byte>;

    VideoDecoder() = default;
    ~VideoDecoder() { close(); }
    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // Begins a video with these parameter sets, whose pictures' units each stand behind their length in so many bytes. One that is open goes on if they are the same.
    OSStatus open(video::Codec codec, std::span<const Bytes> sets, uint32_t length_bytes);
    // The picture's Y'CbCr in video range, in 10 bits for HDR, and its alpha as a third plane if the video has that layer. Nothing when it can't be decoded, and nothing for one whose pixels aren't wanted.
    Retained<CVPixelBufferRef> decode(Bytes picture, bool wanted = true);
    // The next picture then has to need no other.
    void close();
    bool is_open() const { return session_ != nullptr; }
    // The open video's.
    LightCurve curve() const;
    // Whether its red, green and blue are BT.2020's.
    bool in_bt2020() const;

private:
    // The parameter sets the session was opened with.
    std::vector<std::byte> sets_;
    Retained<CMVideoFormatDescriptionRef> format_;
    Retained<VTDecompressionSessionRef> session_;
};

} // namespace dv::render
