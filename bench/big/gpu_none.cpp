#include <cstring>
#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "measure.hpp"
#include "show.hpp"

namespace big {

namespace {

using namespace dv::render;

// Takes buffers and textures into memory of its own, as a GPU that shares its memory with the CPU does, and draws nothing.
class KeepingDevice final : public Device {
public:
    uint32_t features() const override { return kAllFeatures; }
    Limits limits() const override { return {16384, kLargest, kLargest, kLargest, {UINT32_MAX, UINT32_MAX, UINT32_MAX}}; }
    // An iPad's kind of code, so its renderer asks for what an iPad's does.
    Code code() const override { return Code::Msl; }
    bool clip_y_down() const override { return false; }
    uint64_t binding_alignment() const override { return 16; }

    DeviceHandle create_buffer(const BufferInfo& info) override { return keep(info.bytes); }
    DeviceHandle create_texture(const TextureInfo& info) override {
        const uint64_t row = uint64_t(info.width) * bytes_per_pixel(info.format);
        const DeviceHandle h = keep(row * info.height);
        kept_.at(h).row = row;
        return h;
    }
    DeviceHandle create_sampler(const SamplerInfo&) override { return keep(0); }
    std::function<DeviceHandle()> compile_pipeline(const PipelineInfo&, std::string*) override {
        return [this] { return keep(0); };
    }
    void destroy(DeviceHandle h) override {
        copy();
        const auto at = kept_.find(h);
        if (at == kept_.end()) return;
        bytes_ -= at->second.size;
        kept_.erase(at);
    }

    void write_buffer(DeviceHandle h, uint64_t offset, std::span<const std::byte> bytes) override { std::memcpy(kept_.at(h).bytes.get() + offset, bytes.data(), bytes.size()); }
    void zero_buffer(DeviceHandle h) override { std::memset(kept_.at(h).bytes.get(), 0, kept_.at(h).size); }
    // A GPU does this beside the frame, so it is done while the frame waits for the GPU.
    void copy_buffer(DeviceHandle from, DeviceHandle to, uint64_t offset, uint64_t bytes) override { copies_.push_back({from, to, offset, bytes}); }
    void copy() {
        for (const Copy& c : std::exchange(copies_, {})) std::memcpy(kept_.at(c.to).bytes.get() + c.offset, kept_.at(c.from).bytes.get() + c.offset, c.bytes);
    }
    void write_rows(DeviceHandle h, uint32_t first, std::span<const std::byte> pixels) override { write_buffer(h, first * kept_.at(h).row, pixels); }

    void begin_render_pass(const RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const Call&) override {}
    bool submit(std::string*) override { return true; }
    bool read_texture(DeviceHandle, std::vector<std::byte>&) override { return false; }
    bool read_buffer(DeviceHandle, uint64_t, uint64_t, std::vector<std::byte>&) override { return false; }

    uint64_t bytes() const { return bytes_; }

private:
    static constexpr uint64_t kLargest = uint64_t(8) << 30;
    struct Kept {
        // Not written at first, so only what is used takes memory.
        std::unique_ptr<std::byte[]> bytes;
        uint64_t size = 0, row = 0;
    };
    DeviceHandle keep(uint64_t size) {
        kept_.emplace(++last_, Kept{std::unique_ptr<std::byte[]>(new std::byte[size]), size});
        bytes_ += size;
        return last_;
    }

    struct Copy {
        DeviceHandle from, to;
        uint64_t offset, bytes;
    };
    std::vector<Copy> copies_;
    std::unordered_map<DeviceHandle, Kept> kept_;
    DeviceHandle last_ = kNoHandle;
    uint64_t bytes_ = 0;
};

class NoGpu final : public Gpu {
public:
    Device& device() override { return device_; }
    double wait_ms() override {
        const Clock::time_point began = Clock::now();
        device_.copy();
        return ms_since(began);
    }
    double mb() const override { return double(device_.bytes()) / 1e6; }

private:
    KeepingDevice device_;
};

} // namespace

std::unique_ptr<Gpu> open_gpu() { return std::make_unique<NoGpu>(); }

} // namespace big
