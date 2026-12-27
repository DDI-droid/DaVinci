#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "render/vulkan_device.hpp"

// What turns pictures into video: NVENC on a machine that has it, and a stand-in in tests.
namespace dv::stream {

struct VideoFormat {
    uint32_t width = 0, height = 0;
    // The bytes from row to row of its inputs: RGBA of 8 bits each, as a surface's pixels are.
    uint32_t stride = 0;
    // A second layer for the transparency, which costs time and bytes.
    bool alpha = false;
    float rate = 60;
    uint32_t bits_per_second = 0;
};

struct EncodedPicture {
    std::vector<std::byte> hevc;
    // The newest picture it builds on; 0 when it needs none.
    uint32_t after = 0;
};

// One session, used by one thread at a time.
class VideoEncoder {
public:
    virtual ~VideoEncoder() = default;
    // Encodes the picture in this input as the video's picture `number`; nothing when the encoder failed.
    virtual std::optional<EncodedPicture> encode(uint32_t input, uint32_t number, bool from_nothing) = 0;
    // This picture and those after it never arrived, so the next one does without them.
    virtual void lost(uint32_t number) = 0;
};

// Memory the GPU writes pictures into and an encoder reads them from; whoever made the buffer destroys it.
struct EncoderInput {
    virtual ~EncoderInput() = default;
    render::DeviceHandle buffer = render::kNoHandle;
};

// The machine's encoders. Inputs are made on the thread that draws, sessions on a picture's own.
class Encoders {
public:
    virtual ~Encoders() = default;
    // Nothing when the encoder cannot read this GPU's memory.
    virtual std::unique_ptr<EncoderInput> make_input(render::VulkanDevice& device, uint64_t bytes) = 0;
    // Nothing, and why, when every session the GPU allows is taken.
    virtual std::unique_ptr<VideoEncoder> open(const VideoFormat& format, std::span<const std::unique_ptr<EncoderInput>> inputs, std::string* why) = 0;
};

} // namespace dv::stream
