#pragma once
#include "davinci/render/device.hpp"

// A device that forwards to a real one but can report smaller limits, fail to make buffers of one size or any pipeline, or fail a submit.
namespace gputest {

class FaultyDevice final : public dv::render::Device {
    dv::render::Device& d_;

public:
    explicit FaultyDevice(dv::render::Device& real) : d_(real), limits_(real.limits()) {}

    dv::render::Limits limits_;
    uint64_t refuse_buffer_bytes = 0;
    bool fail_next_submit = false;
    // Why it makes no pipeline, unless empty, and how often it was asked for one.
    std::string refuse_pipelines;
    int pipelines_asked = 0;

    uint32_t features() const override { return d_.features(); }
    dv::render::Limits limits() const override { return limits_; }
    dv::render::Code code() const override { return d_.code(); }
    bool clip_y_down() const override { return d_.clip_y_down(); }
    uint64_t binding_alignment() const override { return d_.binding_alignment(); }

    dv::render::DeviceHandle create_buffer(const dv::render::BufferInfo& info) override {
        return info.bytes == refuse_buffer_bytes ? dv::render::kNoHandle : d_.create_buffer(info);
    }
    dv::render::DeviceHandle create_texture(const dv::render::TextureInfo& info) override { return d_.create_texture(info); }
    dv::render::DeviceHandle create_sampler(const dv::render::SamplerInfo& info) override { return d_.create_sampler(info); }
    dv::render::DeviceHandle create_pipeline(const dv::render::PipelineInfo& info, std::string* error) override {
        ++pipelines_asked;
        if (refuse_pipelines.empty()) return d_.create_pipeline(info, error);
        if (error) *error = refuse_pipelines;
        return dv::render::kNoHandle;
    }
    void destroy(dv::render::DeviceHandle h) override { d_.destroy(h); }

    void write_buffer(dv::render::DeviceHandle b, uint64_t offset, std::span<const std::byte> bytes) override { d_.write_buffer(b, offset, bytes); }
    void zero_buffer(dv::render::DeviceHandle b) override { d_.zero_buffer(b); }
    void write_texture(dv::render::DeviceHandle t, std::span<const std::byte> pixels) override { d_.write_texture(t, pixels); }

    void begin_render_pass(const dv::render::RenderPassInfo& info) override { d_.begin_render_pass(info); }
    void end_render_pass() override { d_.end_render_pass(); }
    void execute(const dv::render::Call& call) override { d_.execute(call); }

    bool submit(std::string* error) override {
        bool ok = d_.submit(error);
        if (!std::exchange(fail_next_submit, false)) return ok;
        if (error) *error = "the device was lost (simulated)";
        return false;
    }
    bool read_texture(dv::render::DeviceHandle t, std::vector<std::byte>& out) override { return d_.read_texture(t, out); }
    bool read_buffer(dv::render::DeviceHandle b, uint64_t offset, uint64_t size, std::vector<std::byte>& out) override {
        return d_.read_buffer(b, offset, size, out);
    }
};

} // namespace gputest
