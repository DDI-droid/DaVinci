#pragma once
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/render/device.hpp"

// The node's backend: Vulkan 1.3, headless, rendering into textures that are read back or handed to the encoder.
namespace dv::render {

struct VulkanOptions {
    // Turns on the Khronos validation layer, synchronization checks included, when installed; its errors are counted.
    bool validation = false;
    // Picks the first device whose name contains this; empty takes the first suitable device.
    std::string device_name;
};

// GPU time from the previous step's end to this one's: a pipeline call by its entry points, or a copy or fill.
struct StepTime {
    std::string step;
    double ms = 0;
};

// Vertex and fragment shader invocations over a submit, as the GPU counts them.
struct Invocations {
    uint64_t vertex = 0, fragment = 0;
};

// A buffer in the CPU's memory that the GPU writes; `bytes` stay in place while the buffer lives.
struct ReadBack {
    DeviceHandle buffer = kNoHandle;
    const std::byte* bytes = nullptr;
};

// A buffer in the GPU's memory that another library in this process opens through `fd`, which the caller closes or hands on.
struct Shared {
    DeviceHandle buffer = kNoHandle;
    int fd = -1;
    uint64_t allocated = 0;
};

// A buffer of another process by its dmabuf, which stays the caller's: 4 bytes a pixel, red or blue first.
struct DmaBuf {
    static constexpr uint32_t kPlanes = 4;
    int fd = -1;
    uint32_t width = 0, height = 0;
    bool blue_first = true;
    uint64_t modifier = 0;
    uint32_t planes = 1;
    std::array<uint32_t, kPlanes> offsets{}, strides{};
    bool operator==(const DmaBuf&) const = default;
};

class VulkanDevice : public Device {
public:
    // Opens a device, or returns nothing and says why.
    static std::unique_ptr<VulkanDevice> open(const VulkanOptions& options, std::string* error);
    VulkanDevice(VulkanDevice&&) noexcept;
    ~VulkanDevice() override;

    // The GPU's name and the driver's name and version, for logs and test output.
    std::string description() const;
    // Whether validation with synchronization checks is on; errors reported since the device opened, and the first.
    bool validating() const;
    uint32_t validation_errors() const;
    std::string first_validation_error() const;
    // Timestamps after each step from the next recording on; off by default, and may stop steps overlapping.
    void set_timing(bool on);
    // Whether the queue has timestamps.
    bool can_time() const;
    // The last submit's step times in record order, or none.
    std::vector<StepTime> step_times() const;
    // The last timed submit's shader invocations, where the device counts pipeline statistics.
    std::optional<Invocations> invocations() const;
    // The GPU itself, by the id CUDA knows it by too.
    std::array<uint8_t, 16> uuid() const;

    // While held, a submit sends nothing, so a rendering and what is recorded after it go to the GPU together.
    void hold(bool on);
    // Sends what was recorded and doesn't wait: this sending's number, or 0 and why. The CPU may read `read_back` once it is done.
    uint64_t send(std::span<const DeviceHandle> read_back, std::string* error);
    // Waits until the sending with this number is done; false when the GPU failed. Any thread may call it.
    bool wait(uint64_t sending) const;
    // Whether the GPU is gone, so that nothing more can be drawn.
    bool lost() const;

    std::optional<ReadBack> create_read_back(uint64_t bytes);
    // Nothing where the driver shares no memory.
    std::optional<Shared> create_shared(uint64_t bytes);
    // Copies `rows` rows of `row` bytes, each buffer with its own distance from row to row.
    void copy_rows(DeviceHandle from, uint64_t from_stride, DeviceHandle to, uint64_t to_stride, uint64_t row, uint32_t rows);

    // The buffer itself as a texture that shaders sample, opaque and otherwise as it is; nothing where this GPU can't read it, and then why.
    DeviceHandle import_texture(const DmaBuf& from, std::string* error);
    // Its pixels are the other process's but between these two; the second sends what was recorded, and returns as send does.
    void borrow(DeviceHandle imported);
    uint64_t hand_back(DeviceHandle imported, std::string* error);

    uint32_t features() const override;
    Limits limits() const override;
    Code code() const override { return Code::Spirv; }
    bool clip_y_down() const override { return true; }
    uint64_t binding_alignment() const override;

    DeviceHandle create_buffer(const BufferInfo& info) override;
    DeviceHandle create_texture(const TextureInfo& info) override;
    DeviceHandle create_sampler(const SamplerInfo& info) override;
    std::function<DeviceHandle()> compile_pipeline(const PipelineInfo& info, std::string* error) override;
    void destroy(DeviceHandle h) override;

    void write_buffer(DeviceHandle buffer, uint64_t offset, std::span<const std::byte> bytes) override;
    void zero_buffer(DeviceHandle buffer) override;
    void copy_buffer(DeviceHandle from, DeviceHandle to, uint64_t offset, uint64_t bytes) override;
    void write_rows(DeviceHandle texture, uint32_t first, std::span<const std::byte> pixels) override;

    void begin_render_pass(const RenderPassInfo& info) override;
    void end_render_pass() override;
    void execute(const Call& call) override;

    bool submit(std::string* error) override;
    bool read_texture(DeviceHandle texture, std::vector<std::byte>& out) override;
    bool read_buffer(DeviceHandle buffer, uint64_t offset, uint64_t size, std::vector<std::byte>& out) override;

    struct Impl;

private:
    explicit VulkanDevice(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace dv::render
