#pragma once
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>

#include "davinci/lib/order.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/device.hpp"
#include "davinci/render/draw_order.hpp"
#include "davinci/render/gpu_scene.hpp"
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
    // Draws this entity alone, with nothing under or over it; none draws them all.
    Id only;
    // The frame's time in seconds of a steady clock: with it, what another machine moves is drawn on its way between the places it sent, and what comes is prepared over as many frames as it takes.
    std::optional<double> shown_at;
};

struct Refusal {
    Id element;
    std::string reason;
    // Only because a payload is still being read or decoded or a shader compiled, so it is drawn soon.
    bool loading = false;
};

// What the renderer keeps between renderings, on the device and in memory.
struct RenderStats {
    size_t pooled = 0, kept = 0, payloads = 0, persistent = 0, descriptions = 0, shaders = 0;
    // Bytes made of payloads that aren't all on the device yet.
    size_t made_bytes = 0;
};

struct RenderResult {
    // Elements drawn by descriptions of their own, and items the GPU scene gave the GPU to cull and draw.
    uint32_t drawn = 0;
    uint32_t scene_items = 0;
    std::vector<Refusal> refused;
    // Whether part of a description is still on its way here.
    bool to_come = false;
    // Whether the one drawn alone wasn't, as code of its newest description is still on its way or being compiled.
    bool awaits_code = false;
    // Why the device failed the whole rendering; empty when it did not.
    std::string failed;
};

class Renderer {
public:
    // Draws in the order `order` keeps, the library's; for a screen, `places` are its hit tests, and what is far from the view is not held.
    Renderer(World& w, Device& d, const order::Index& order, const input::Picking* places = nullptr);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Draws the elements in view into `target`, a working-format texture of the viewer's screen; returns when done.
    RenderResult render(const ViewParams& view, DeviceHandle target, uint32_t width, uint32_t height, const RenderOptions& options = {});

    // The elements with descriptions of their own that a rendering would draw, in board order.
    std::vector<Id> visible(const ViewParams& view, const RenderOptions& options = {});

    // Item-maker kinds stay hidden until an instances description is set.
    void set_scene(Hash128 description) { scene_description_ = description; }
    GpuScene& scene() { return *scene_; }

    // The payload views this renderer knows; code adds its own.
    PayloadViews& views() { return views_; }

    // The device's handle for an element's persistent resource, once a rendering has made it.
    DeviceHandle persistent(Id element, Hash128 description, std::string_view name) const;

    RenderStats stats() const;

private:
    struct Prepared;
    struct Bound;
    struct Together;
    struct Kept {
        DeviceHandle handle = kNoHandle;
        uint64_t used = 0;
    };
    // A payload on its way to the device.
    struct Coming;
    // A payload made into GPU data through a view, for a usage.
    struct PayloadKey {
        Hash128 payload;
        std::string view;
        uint32_t usage = 0;
        // How often a picture of the scene is halved, as it is shown small; none for all else, which always gets all of it.
        std::optional<uint32_t> halvings;
        bool operator<(const PayloadKey& o) const;
        bool same_picture(const PayloadKey& o) const;
    };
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
    struct Compiled;
    using Pipelines = std::vector<std::shared_ptr<Compiled>>;
    // What an entity was last drawn with, which it keeps until what it changed to is here; its pipelines also while it is out of view.
    struct Shown {
        Hash128 description;
        std::map<std::string, Hash128> payloads;
        Pipelines pipelines;
    };
    struct CachedDescription {
        std::shared_ptr<const Description> d;
        uint64_t used = 0;
    };
    // One of the scene's arrays on the device: the bytes bound, in a buffer of `capacity` bytes, and the larger one that is taking over.
    struct SceneBuffer {
        DeviceHandle handle = kNoHandle, next = kNoHandle;
        uint64_t bytes = 0, capacity = 0, next_capacity = 0, copied = 0;
    };

    std::shared_ptr<const Description> description(Hash128 h, std::string& error);
    struct ShaderEntry {
        Shader shader;
        std::vector<std::shared_ptr<const PayloadBytes>> code;
        uint64_t used = 0;
    };
    const ShaderEntry* shader(Hash128 h, std::string& error);
    std::vector<StageCode> stages(const ShaderEntry& s, const Pipeline& pl) const;
    bool prepare(Id id, Hash128 with, Prepared& p, uint32_t width, uint32_t height, std::string& error);
    void resource_usage(Prepared& p);
    void touch_look(const Shown& shown);
    void warm_near(const ViewParams& view, const RenderOptions& options);
    void tell_failure(Id id, const std::string& why);
    // How the library draws a model whose file has been read; empty for any other entity.
    Hash128 library_look(Id id) const;
    bool prepare_scene(Hash128 with, Id alone, Prepared& p, uint32_t width, uint32_t height, std::vector<Refusal>& refused, std::string& error);
    bool find_shaders(Prepared& p, std::string& error);
    void compile_scene();
    bool prepare_described(Prepared& p, uint32_t width, uint32_t height, std::string& error);
    bool sync_scene(std::string& error);
    bool make_room(SceneBuffer& b, uint64_t bytes, uint64_t last = 0);
    bool bind_resources(Prepared& p, uint32_t width, uint32_t height, std::string& error);
    bool bind_world(Prepared& p, uint32_t index, const Resource& r, uint32_t usage, std::string& error);
    std::string check_component_binds(const Prepared& p, uint32_t index, const TypeInfo& t) const;
    void note_missing(Hash128 h);
    bool payload_of(Id entity, const Resource& r, Hash128& h, std::string& error) const;
    uint32_t halvings_to_a_piece(const PayloadKey& key) const;
    PayloadKey asked(Id entity, const Resource& r, Hash128 payload, uint32_t usage, bool in_scene) const;
    PayloadGpu* there(PayloadKey key);
    std::shared_ptr<Coming> ask_for(Id entity, const Resource& r, const PayloadKey& key);
    OnDevice on_device(Id entity, const Resource& r, const PayloadKey& key, bool first, std::string& error);
    bool wanted(const PayloadKey& key, const Coming& c) const;
    void tell(const Coming& c);
    void give_turn();
    void bring_payloads(std::chrono::steady_clock::time_point until);
    bool make_ahead(const PayloadKey& key, const std::shared_ptr<Coming>& c);
    bool send(const PayloadKey& key, const std::shared_ptr<Coming>& c, std::chrono::steady_clock::time_point until);
    void let_go(const PayloadKey& key);
    OnDevice payload_here(Id entity, const Resource& r, uint32_t usage, bool in_scene, bool first, std::string& error);
    OnDevice image_here(Id entity, bool first);
    bool component_here(const Prepared& p, const std::string& type);
    bool bind_payload(Id entity, const Resource& r, bool all_here, uint32_t usage, bool in_scene, Bound& b, std::string& error);
    void bind_segment_payloads(Prepared& p, std::vector<Refusal>& refused);
    DeviceHandle placeholder_texture();
    PayloadGpu make_payload(GpuData& data, uint32_t usage);
    bool fits(const Prepared& p, uint32_t index, uint64_t& total, std::string& error) const;
    bool check_commands(const Prepared& p, uint32_t width, uint32_t height, std::string& error) const;
    bool make_pipelines(Prepared& p, std::string& error);
    void compile(const std::shared_ptr<Compiled>& c, Id entity);
    Call call_of(const Prepared& p, const Command& c, uint32_t width, uint32_t height, uint32_t segment) const;
    void record_pass(Together& t, const Prepared& p, const Pass& pass, uint32_t width, uint32_t height, uint32_t first, uint32_t end);
    void draw(Together& t);
    DeviceHandle pooled(const Pooled& want);
    DeviceHandle zeroed_buffer(const BufferInfo& info);
    DeviceHandle zeroed_texture(const TextureInfo& info);
    DeviceHandle kept(std::map<std::string, Kept>& in, const std::string& key, const std::function<DeviceHandle()>& make);
    DeviceHandle persistent_resource(const Prepared& p, const std::string& name, const std::function<DeviceHandle()>& make);
    void sweep(std::map<std::string, Kept>& in);
    void sweep_pipelines();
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
    // Counts renderings, and the board step of the last one.
    uint64_t rendering_ = 0, rendered_at_ = 0;
    std::unordered_map<Hash128, CachedDescription, Hash128Hash> descriptions_;
    std::unordered_map<Hash128, ShaderEntry, Hash128Hash> shaders_;
    std::map<std::string, std::shared_ptr<Compiled>> pipelines_;
    std::map<std::string, Kept> samplers_, constants_;
    std::map<PersistentKey, DeviceHandle> persistent_;
    // Those all of which is on the device, those that are not or can't be, and the one that is there in part.
    std::map<PayloadKey, PayloadGpu> payload_data_;
    std::map<PayloadKey, std::shared_ptr<Coming>> coming_;
    std::shared_ptr<Coming> sending_;
    // The bytes that those being made and those made take.
    uint64_t ahead_ = 0;
    // Until when this rendering prepares what comes, and the place whose surroundings come first.
    MakingTime making_;
    // What this rendering shows of the board; none while it draws one entity alone.
    std::optional<ViewParams> view_;
    struct Warmed { Shown look; uint64_t used = 0; };
    std::unordered_map<uint64_t, Warmed> warmed_;
    std::vector<Id> near_candidates_;
    size_t near_cursor_ = 0;
    std::optional<GpuScene::Near> collecting_near_;
    // The rendering in which an entity first found no time for a small payload, and the one whose turn it is now, whatever the time.
    std::unordered_map<uint64_t, uint64_t> late_;
    Id turn_;
    std::unordered_map<uint64_t, Shown> shown_;
    // The library's description for models, as this frame found it.
    Hash128 models_look_;
    Shown scene_shown_;
    // Whether what is being prepared lacks something that is still to come, and whether that is being read, decoded or compiled here.
    bool to_come_ = false, loading_ = false;
    PayloadViews views_;
    std::vector<Pooled> pool_;
    std::vector<std::byte> staged_;
    DeviceHandle upload_buffer_ = kNoHandle;
    uint64_t upload_capacity_ = 0;
    Target target_;
    std::unique_ptr<GpuScene> scene_;
    Hash128 scene_description_;
    SceneBuffer scene_items_, scene_elements_, scene_order_, scene_atlas_;
    std::vector<Segment> segments_;
};

} // namespace dv::render
