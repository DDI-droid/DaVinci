#pragma once
#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include "davinci/render/device.hpp"

#ifdef __OBJC__
@class MTLCompileOptions;
#endif

// The iPad's backend: Metal, with resources Metal tracks hazards for, rendering into textures.
namespace dv::render {

#ifdef __OBJC__
// How a shader record's Metal source is compiled, here and by whoever draws on a queue beside this one: fast math off, so results match the node's.
MTLCompileOptions* msl_options();
#endif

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

    // The device's id<MTLDevice>, unretained, for a CAMetalLayer on the same GPU.
    void* native_device() const;
    // An outside id<MTLTexture>, such as a drawable, held until destroy(); kNoHandle unless it matches info.
    DeviceHandle adopt_texture(void* texture, const TextureInfo& info);

    // While held, a submit sends nothing, so that a rendering can go to the GPU by send().
    void hold(bool on);
    // Hands the GPU what was recorded and goes on; false, saying why, when the GPU failed something since the last report.
    bool send(std::string* error);
    // Whether the GPU needs longer than this for what it was sent. It goes by how long the last one took, and waits when that doesn't tell.
    bool busy(std::chrono::microseconds patience = {});

    uint32_t features() const override;
    Limits limits() const override;
    Code code() const override { return Code::Msl; }
    bool clip_y_down() const override { return false; }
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
    explicit MetalDevice(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace dv::render
