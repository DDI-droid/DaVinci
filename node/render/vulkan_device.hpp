#pragma once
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

// GPU time from the end of the previous recorded step to the end of this one: a pipeline's call, named by its entry
// points, or a copy or fill.
struct StepTime {
    std::string step;
    double ms = 0;
};

// Vertex and fragment shader invocations over a submit, as the GPU counts them.
struct Invocations {
    uint64_t vertex = 0, fragment = 0;
};

class VulkanDevice final : public Device {
public:
    // Opens a device, or returns nothing and says why.
    static std::unique_ptr<VulkanDevice> open(const VulkanOptions& options, std::string* error);
    ~VulkanDevice() override;

    // The GPU's name and the driver's name and version, for logs and test output.
    std::string description() const;
    // Whether validation with synchronization checks is on; errors reported since the device opened, and the first.
    bool validating() const;
    uint32_t validation_errors() const;
    std::string first_validation_error() const;
    // With timing on, recordings from the next one on put a GPU timestamp after each step, which can stop steps
    // overlapping; off by default. Whether the queue has timestamps; the last submit's steps in record order, or none.
    void set_timing(bool on);
    bool can_time() const;
    std::vector<StepTime> step_times() const;
    // The last timed submit's shader invocations, where the device counts pipeline statistics.
    std::optional<Invocations> invocations() const;

    uint32_t features() const override;
    Limits limits() const override;
    Code code() const override { return Code::Spirv; }
    bool clip_y_down() const override { return true; }
    uint64_t binding_alignment() const override;

    DeviceHandle create_buffer(const BufferInfo& info) override;
    DeviceHandle create_texture(const TextureInfo& info) override;
    DeviceHandle create_sampler(const SamplerInfo& info) override;
    DeviceHandle create_pipeline(const PipelineInfo& info, std::string* error) override;
    void destroy(DeviceHandle h) override;

    void write_buffer(DeviceHandle buffer, uint64_t offset, std::span<const std::byte> bytes) override;
    void zero_buffer(DeviceHandle buffer) override;
    void write_texture(DeviceHandle texture, std::span<const std::byte> pixels) override;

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
