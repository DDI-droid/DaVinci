#pragma once
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "davinci/render/shader.hpp"

// What a GPU backend implements (Vulkan on the node, Metal on the iPad); core turns descriptions into these calls.
namespace dv::render {

using DeviceHandle = uint32_t;
constexpr DeviceHandle kNoHandle = 0;

// Everything a resource is used for over its life; a device creates it to allow exactly these.
enum Usage : uint32_t {
    kUseUniform = 1u << 0,
    kUseStorage = 1u << 1,
    kUseIndex = 1u << 2,
    kUseIndirect = 1u << 3,
    kUseSampled = 1u << 4,
    kUseAttachment = 1u << 5,
    kUseStorageTexture = 1u << 6,
    kUseUpload = 1u << 7,
};

struct BufferInfo {
    uint64_t bytes = 0;
    uint32_t usage = 0;
};

struct TextureInfo {
    uint32_t width = 0, height = 0;
    Format format = kWorkingFormat;
    uint32_t usage = 0;
};

struct SamplerInfo {
    Filter filter = Filter::Linear;
    Address address = Address::Clamp;
};

enum class Code : uint8_t { Spirv, Msl };

// One stage's code for this device: the SPIR-V module and the entry point to run, or the entry point's Metal source.
struct StageCode {
    Stage stage = Stage::Vertex;
    std::string entry;
    std::span<const std::byte> code;
};

struct PipelineInfo {
    const Shader* shader = nullptr;
    std::vector<StageCode> stages;
    const Pipeline* state = nullptr;
    std::vector<Format> colors;
    bool has_depth = false;
};

// How a pass or a dispatch touches a resource. Vulkan places barriers from these; Metal tracks hazards itself.
enum class Access : uint8_t { Uniform, StorageRead, StorageWrite, Sampled, StorageTextureWrite, Index, Indirect, Color, Depth };

struct Use {
    DeviceHandle resource = kNoHandle;
    Access access = Access::Uniform;
};

// A parameter takes a whole texture or sampler, or a range of a buffer.
struct Binding {
    const Param* param = nullptr;
    DeviceHandle resource = kNoHandle;
    uint64_t offset = 0, size = 0;
};

struct Target {
    DeviceHandle texture = kNoHandle;
    Load load = Load::Keep;
    Vec4 clear{};
};

struct RenderPassInfo {
    std::vector<Target> colors;
    Target depth;
    uint32_t width = 0, height = 0;
    std::vector<Use> uses;
};

// A draw inside a render pass, or a dispatch outside one; counts are resolved numbers.
struct Call {
    Action action = Action::Draw;
    DeviceHandle pipeline = kNoHandle;
    std::vector<Binding> bindings;
    uint32_t counts[3] = {0, 1, 1};
    DeviceHandle indices = kNoHandle;
    DeviceHandle indirect = kNoHandle;
    uint64_t indirect_offset = 0;
    std::vector<Use> uses;
};

// The largest textures, buffers, bound ranges and dispatches a device runs; descriptions past them are refused.
struct Limits {
    uint32_t texture_size = 0;
    uint64_t buffer_bytes = 0;
    uint64_t uniform_range = 0;
    uint64_t storage_range = 0;
    uint32_t dispatch[3] = {};
};

class Device {
public:
    virtual ~Device() = default;

    virtual uint32_t features() const = 0;
    virtual Limits limits() const = 0;
    virtual Code code() const = 0;
    // Whether clip-space y grows downward on the target, as in Vulkan; Metal's grows upward.
    virtual bool clip_y_down() const = 0;
    // The alignment of a buffer range bound as a uniform or storage parameter.
    virtual uint64_t binding_alignment() const = 0;

    // Each returns kNoHandle when the device cannot make it.
    virtual DeviceHandle create_buffer(const BufferInfo& info) = 0;
    virtual DeviceHandle create_texture(const TextureInfo& info) = 0;
    virtual DeviceHandle create_sampler(const SamplerInfo& info) = 0;
    DeviceHandle create_pipeline(const PipelineInfo& info, std::string* error) {
        const std::function<DeviceHandle()> take_in = compile_pipeline(info, error);
        return take_in ? take_in() : kNoHandle;
    }
    // The slow part of that, for any thread; what it returns takes the pipeline in on the thread that draws, and is empty when the device can't make it.
    virtual std::function<DeviceHandle()> compile_pipeline(const PipelineInfo& info, std::string* error) = 0;
    virtual void destroy(DeviceHandle h) = 0;

    // CPU writes, made outside passes; they reach the GPU in the order they are made, before what is recorded after them.
    virtual void write_buffer(DeviceHandle buffer, uint64_t offset, std::span<const std::byte> bytes) = 0;
    // Zeros over the whole buffer, written by the GPU.
    virtual void zero_buffer(DeviceHandle buffer) = 0;
    // The same range of one buffer into another, by the GPU.
    virtual void copy_buffer(DeviceHandle from, DeviceHandle to, uint64_t offset, uint64_t bytes) = 0;
    // Tightly packed pixels for the whole texture.
    void write_texture(DeviceHandle texture, std::span<const std::byte> pixels) { write_rows(texture, 0, pixels); }
    // The same for some of its rows, from `first` on.
    virtual void write_rows(DeviceHandle texture, uint32_t first, std::span<const std::byte> pixels) = 0;

    virtual void begin_render_pass(const RenderPassInfo& info) = 0;
    virtual void end_render_pass() = 0;
    virtual void execute(const Call& call) = 0;

    // Sends what was recorded since the last submit and waits for the GPU; false, saying why, when the GPU failed it.
    virtual bool submit(std::string* error) = 0;
    // Reads back after a submit: tightly packed pixels, or a range of a buffer.
    virtual bool read_texture(DeviceHandle texture, std::vector<std::byte>& out) = 0;
    virtual bool read_buffer(DeviceHandle buffer, uint64_t offset, uint64_t size, std::vector<std::byte>& out) = 0;
};

uint32_t bytes_per_pixel(Format f);

} // namespace dv::render
