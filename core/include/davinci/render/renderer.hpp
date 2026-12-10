#pragma once
#include <map>
#include <memory>
#include <unordered_map>

#include "davinci/lib/order.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/device.hpp"
#include "davinci/render/payload_view.hpp"
#include "davinci/render/world_data.hpp"

// Draws a board's elements through a device by executing their render descriptions; shared by both backends.
namespace dv::render {

// Renderings an unused cached resource survives before it is freed.
constexpr uint64_t kKeepRenderings = 120;
// The most GPU memory one description's own resources may take.
constexpr uint64_t kMaxDescriptionBytes = uint64_t(512) << 20;
// The most vertices, indices or instances one draw may count.
constexpr uint32_t kMaxDrawCount = 1u << 26;

struct RenderOptions {
    bool clear = true;
    // One bit per RenderMethod; elements drawn by other methods are skipped.
    uint32_t methods = ~0u;
};

struct Refusal {
    Id element;
    std::string reason;
};

// What the renderer keeps between renderings, on the device and in memory.
struct RenderStats {
    size_t pooled = 0, kept = 0, payloads = 0, persistent = 0, descriptions = 0, shaders = 0;
};

struct RenderResult {
    uint32_t drawn = 0;
    std::vector<Refusal> refused;
    // Why the device failed the whole rendering; empty when it did not.
    std::string failed;
};

// Draw order: lower layers first, then tree order (a parent before its children, siblings by key), then id.
struct DrawKey {
    int32_t layer = 0;
    uint32_t rank = 0;
    Id id;
};
bool drawn_before(const DrawKey& a, const DrawKey& b);
DrawKey draw_key(const WorldPlacement& at, Id id, const order::Index& order);

class Renderer {
public:
    // Draws in the order `order` keeps, the library's.
    Renderer(World& w, Device& d, const order::Index& order);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Draws every element in view that carries a render description into `target`, a texture of the working format
    // that covers the viewer's screen at width x height pixels. Returns once the device has finished it.
    RenderResult render(const ViewParams& view, DeviceHandle target, uint32_t width, uint32_t height, const RenderOptions& options = {});

    // The elements a rendering would draw, in board order.
    std::vector<Id> visible(const ViewParams& view, uint32_t width, uint32_t height, const RenderOptions& options = {});

    // The payload views this renderer knows; code adds its own.
    PayloadViews& views() { return views_; }

    // The device's handle for an element's persistent resource, once a rendering has made it.
    DeviceHandle persistent(Id element, Hash128 description, std::string_view name) const;

    RenderStats stats() const;

private:
    struct Prepared;
    struct Kept {
        DeviceHandle handle = kNoHandle;
        uint64_t used = 0;
    };
    // A payload made into GPU data through a view.
    struct PayloadGpu {
        Kept kept;
        uint64_t size = 0;
        uint32_t width = 0, height = 0;
        Format format = kWorkingFormat;
    };
    struct Pooled {
        BufferInfo buffer;
        TextureInfo texture;
        bool is_texture = false;
        DeviceHandle handle = kNoHandle;
        bool busy = false;
        uint64_t used = 0;
    };
    // Persistent resources live while their element carries the description that declared them.
    struct PersistentKey {
        uint64_t element = 0;
        Hash128 description;
        std::string name;
        bool operator<(const PersistentKey& o) const;
    };
    struct CachedDescription {
        std::shared_ptr<const Description> d;
        uint64_t used = 0;
    };

    std::shared_ptr<const Description> description(Hash128 h, std::string& error);
    struct ShaderEntry {
        Shader shader;
        std::vector<std::shared_ptr<const std::vector<std::byte>>> code;
        uint64_t used = 0;
    };
    const ShaderEntry* shader(Hash128 h, std::string& error);
    std::vector<StageCode> stages(const ShaderEntry& s, const Pipeline& pl) const;
    bool prepare(Id id, Prepared& p, const ViewParams& view, uint32_t width, uint32_t height, std::string& error);
    bool bind_resources(Prepared& p, uint32_t width, uint32_t height, std::string& error);
    bool bind_world(Prepared& p, uint32_t index, const Resource& r, uint32_t usage, std::string& error);
    std::string check_component_binds(const Prepared& p, uint32_t index, const TypeInfo& t) const;
    bool bind_payload(Prepared& p, uint32_t index, const Resource& r, uint32_t usage, std::string& error);
    PayloadGpu upload_payload(const GpuData& gpu, uint32_t usage);
    bool fits(const Prepared& p, uint32_t index, uint64_t& total, std::string& error) const;
    bool check_commands(const Prepared& p, uint32_t width, uint32_t height, std::string& error) const;
    bool make_pipelines(Prepared& p, std::string& error);
    void record(const Prepared& p, uint32_t width, uint32_t height);
    DeviceHandle pooled(const Pooled& want);
    DeviceHandle zeroed_buffer(const BufferInfo& info);
    DeviceHandle zeroed_texture(const TextureInfo& info);
    DeviceHandle kept(std::map<std::string, Kept>& in, const std::string& key, const std::function<DeviceHandle()>& make);
    DeviceHandle persistent_resource(const Prepared& p, const std::string& name, const std::function<DeviceHandle()>& make);
    void sweep(std::map<std::string, Kept>& in);
    void sweep_payloads();
    void sweep_pool();
    void sweep_sources();
    void sweep_persistent();
    void clear_target(DeviceHandle target, uint32_t width, uint32_t height);
    uint64_t upload(std::span<const std::byte> bytes);
    bool flush_uploads();

    World& w_;
    Device& d_;
    const order::Index& order_;
    uint64_t rendering_ = 0;
    std::unordered_map<Hash128, CachedDescription, Hash128Hash> descriptions_;
    std::unordered_map<Hash128, ShaderEntry, Hash128Hash> shaders_;
    std::map<std::string, Kept> pipelines_, samplers_, constants_;
    std::map<PersistentKey, DeviceHandle> persistent_;
    std::map<std::string, PayloadGpu> payload_data_;
    PayloadViews views_;
    std::vector<Pooled> pool_;
    std::vector<std::byte> staged_;
    DeviceHandle upload_buffer_ = kNoHandle;
    uint64_t upload_capacity_ = 0;
    Target target_;
};

} // namespace dv::render
