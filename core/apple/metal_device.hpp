#pragma once
#include <memory>
#include <string>

#include "davinci/render/device.hpp"

// The iPad's backend: Metal, with resources Metal tracks hazards for, rendering into textures.
namespace dv::render {

class MetalDevice final : public Device {
public:
    // Opens the system's GPU, or returns nothing and says why.
    static std::unique_ptr<MetalDevice> open(std::string* error);
    ~MetalDevice() override;

    // The GPU's name, for logs and test output.
    std::string description() const;
    // Command buffers the GPU failed since the device opened, and the first failure.
    uint32_t errors() const;
    std::string first_error() const;

    // The id<MTLDevice> the device runs on, unretained, so a CAMetalLayer makes its drawables on the same GPU.
    void* native_device() const;
    // A texture made outside the device (an id<MTLTexture>, such as a CAMetalLayer drawable's), used like the device's
    // own and held until destroy(); kNoHandle unless it is a 2D texture of this GPU with info's size, format and usage.
    DeviceHandle adopt_texture(void* texture, const TextureInfo& info);

    uint32_t features() const override;
    Limits limits() const override;
    Code code() const override { return Code::Msl; }
    bool clip_y_down() const override { return false; }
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
    explicit MetalDevice(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace dv::render
