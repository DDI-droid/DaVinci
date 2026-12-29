#pragma once
#include "davinci/render/device.hpp"

// A device that takes everything and draws nothing, for tests of what a machine asks for to draw.
struct NullDevice : dv::render::Device {
    using Handle = dv::render::DeviceHandle;
    Handle next = 1;

    uint32_t features() const override { return dv::render::kAllFeatures; }
    dv::render::Limits limits() const override {
        dv::render::Limits out;
        out.texture_size = 16384;
        out.buffer_bytes = out.uniform_range = out.storage_range = uint64_t(1) << 30;
        out.dispatch[0] = out.dispatch[1] = out.dispatch[2] = 65535;
        return out;
    }
    dv::render::Code code() const override { return dv::render::Code::Msl; }
    bool clip_y_down() const override { return false; }
    uint64_t binding_alignment() const override { return 16; }
    Handle create_buffer(const dv::render::BufferInfo&) override { return next++; }
    Handle create_texture(const dv::render::TextureInfo&) override { return next++; }
    Handle create_sampler(const dv::render::SamplerInfo&) override { return next++; }
    std::function<Handle()> compile_pipeline(const dv::render::PipelineInfo&, std::string*) override {
        return [this] { return next++; };
    }
    void destroy(Handle) override {}
    void write_buffer(Handle, uint64_t, std::span<const std::byte>) override {}
    void zero_buffer(Handle) override {}
    void copy_buffer(Handle, Handle, uint64_t, uint64_t) override {}
    void write_rows(Handle, uint32_t, std::span<const std::byte>) override {}
    void begin_render_pass(const dv::render::RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const dv::render::Call&) override {}
    bool submit(std::string*) override { return true; }
    bool read_texture(Handle, std::vector<std::byte>&) override { return false; }
    bool read_buffer(Handle, uint64_t, uint64_t, std::vector<std::byte>&) override { return false; }
};
