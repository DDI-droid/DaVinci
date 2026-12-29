#pragma once
#include <memory>
#include <string>

#include "render/slang_compiler.hpp"
#include "render/vulkan_device.hpp"

// The two GPU passes of shaders/surface.slang, shared by every picture the node sends.
namespace dv::stream {

// What the first pass finds in a square.
constexpr uint32_t kChanged = 1, kSeeThrough = 2;
// Which squares the second pass copies for the CPU.
enum Ask : uint32_t { kIfChanged = 0, kAlways = 1, kNever = 2 };

// A surface's size as the shader reads it.
struct Layout {
    uint32_t width = 0, height = 0, columns = 0, first = 0, encoded = 0;
};

// The buffers of one picture; `asks` holds the Layout and then, at kAsksAt, an Ask for each square.
struct Buffers {
    render::DeviceHandle asks = render::kNoHandle, pixels = render::kNoHandle, found = render::kNoHandle, copied = render::kNoHandle;
};
constexpr uint64_t kAsksAt = 256;

class Passes {
public:
    static std::unique_ptr<Passes> make(render::VulkanDevice& device, render::Compiled shader, std::string* why);
    ~Passes();
    Passes(const Passes&) = delete;
    Passes& operator=(const Passes&) = delete;

    // A drawing into the surface's pixels, and which squares changed by it.
    void take_drawing(const Layout& layout, render::DeviceHandle drawn, const Buffers& b) const;
    // The squares asked for into memory the CPU reads.
    void copy_squares(const Layout& layout, const Buffers& b) const;

private:
    explicit Passes(render::VulkanDevice& device) : device_(device) {}
    render::DeviceHandle make_pipeline(const std::string& entry, std::string* why);
    void run(render::DeviceHandle pipeline, const std::string& entry, const Layout& layout, render::DeviceHandle drawn, const Buffers& b) const;

    render::VulkanDevice& device_;
    render::Compiled shader_;
    render::DeviceHandle take_ = render::kNoHandle, copy_ = render::kNoHandle;
};

} // namespace dv::stream
