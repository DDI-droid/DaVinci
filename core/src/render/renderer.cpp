#include "davinci/render/renderer.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <set>
#include <tuple>

#include "davinci/lib/loader.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/step_reads.hpp"
#include "lasso_lines.hpp"

namespace dv::render {

namespace {

using Clock = std::chrono::steady_clock;

// What a display's frame may take to prepare what comes, of its 8.3 ms.
constexpr std::chrono::microseconds kPrepareTime{3000};
// How much of a payload is sent at a time.
constexpr uint64_t kPieceBytes = 1 << 20;
// How many bytes made of payloads may wait for their turn on the device; one that is larger waits alone.
constexpr uint64_t kMadeAhead = 256 << 20;
// The scene's buffers are made half as large again as they need to be, and grow by a copy: so much in a frame, or for each new byte what ends it before the smaller one is full.
constexpr uint64_t kLeastSceneBuffer = 64 << 10, kCopiedPerFrame = 4 << 20, kCopiedPerNewByte = 8;

constexpr uint64_t kWorldDataAlign = 16;
constexpr uint64_t kInitialUpload = 64 << 10;
constexpr uint64_t kIndexBytes = 4;
// Bytes one indirect command reads: draw, indexed draw and dispatch arguments.
constexpr uint64_t kDrawArgs = 16, kIndexedArgs = 20, kDispatchArgs = 12;

uint32_t usage_of(ParamKind k) {
    switch (k) {
    case ParamKind::Uniform: return kUseUniform;
    case ParamKind::Storage:
    case ParamKind::StorageRW: return kUseStorage;
    case ParamKind::Texture: return kUseSampled;
    case ParamKind::StorageTexture: return kUseStorageTexture;
    case ParamKind::Sampler: return 0;
    }
    return 0;
}

Access access_of(ParamKind k) {
    switch (k) {
    case ParamKind::Uniform: return Access::Uniform;
    case ParamKind::Storage: return Access::StorageRead;
    case ParamKind::StorageRW: return Access::StorageWrite;
    case ParamKind::Texture: return Access::Sampled;
    case ParamKind::StorageTexture: return Access::StorageTextureWrite;
    case ParamKind::Sampler: return Access::Uniform;
    }
    return Access::Uniform;
}

constexpr uint32_t bit(Access a) { return 1u << uint32_t(a); }
constexpr uint32_t kWrites = bit(Access::StorageWrite) | bit(Access::StorageTextureWrite) | bit(Access::Color) | bit(Access::Depth);

std::string cant_be_drawn(const std::string& why) { return model::kItsFile + ("can't be drawn here: " + why); }

bool is_world(const Resource& r, Source s) { return r.origin == Origin::World && r.world.source == s; }

std::string hex(Hash128 h) {
    char buf[2 * sizeof(Hash128) + 1];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx", (unsigned long long)h.hi, (unsigned long long)h.lo);
    return buf;
}

uint32_t divide_up(uint64_t n, uint32_t by) { return uint32_t((n + by - 1) / by); }

// What counts are measured from in one rendering of one description.
struct Measures {
    uint32_t width = 0, height = 0, instances = 0, segments = 0;
};

uint32_t resolve(const Count& c, const Measures& m) {
    switch (c.basis) {
    case Basis::Constant: return c.value;
    case Basis::Instances: return divide_up(m.instances, c.value);
    case Basis::TargetWidth: return divide_up(m.width, c.value);
    case Basis::TargetHeight: return divide_up(m.height, c.value);
    case Basis::Segments: return divide_up(m.segments, c.value);
    }
    return 0;
}

uint32_t extent(float e, bool relative, uint32_t full) { return relative ? std::max(1u, uint32_t(std::ceil(e * float(full)))) : uint32_t(e); }

// A buffer's bytes for this many items and segments; sizes that follow the scene round up, so the pool can reuse them.
uint64_t buffer_bytes(const Resource& r, uint32_t instances, uint32_t segments) {
    uint64_t bytes = r.bytes + uint64_t(r.per_instance) * instances + uint64_t(r.per_segment) * segments;
    return r.per_instance || r.per_segment ? std::bit_ceil(bytes) : bytes;
}

std::vector<std::byte> padded(const void* data, size_t n) {
    std::vector<std::byte> out(align_up(std::max<size_t>(n, 1), kWorldDataAlign));
    std::memcpy(out.data(), data, n);
    return out;
}

const FieldInfo* hash_field(const TypeInfo& t, std::string_view name) {
    for (const FieldInfo& f : t.fields)
        if (f.name.view() == name && f.kind == Scalar::Hash128) return &f;
    return nullptr;
}

uint64_t indirect_bytes(Action a) { return a == Action::Draw ? kDrawArgs : a == Action::DrawIndexed ? kIndexedArgs : kDispatchArgs; }

bool range_fits(ParamKind k, uint64_t size, const Limits& limits) {
    if (k == ParamKind::Uniform) return size <= limits.uniform_range;
    if (k == ParamKind::Storage || k == ParamKind::StorageRW) return size <= limits.storage_range;
    return true;
}

// A texture is always read by shaders, whatever else it is for.
uint32_t payload_usage(const Resource& r, uint32_t usage) { return r.kind == Kind::Texture ? usage | kUseSampled : usage; }

} // namespace

// A resource as one rendering uses it: a handle and, for data in the upload buffer, its range.
struct Renderer::Bound {
    DeviceHandle handle = kNoHandle;
    uint64_t offset = 0, size = 0;
    bool staged = false;
    uint32_t width = 0, height = 0;
    Format format = kWorkingFormat;
};

// One description ready to record: an element's, or the scene's with its items and segments counted.
struct Renderer::Prepared {
    // The entity it draws, and the one to be drawn again once what it lacks is here.
    Id id, asks;
    Hash128 hash;
    std::shared_ptr<const Description> d;
    std::vector<Bound> bound;
    std::vector<uint32_t> usage;
    std::vector<const Shader*> shaders;
    std::vector<DeviceHandle> pipelines;
    Pipelines compiled;
    // Whether all its shaders are here and compiled.
    bool has_code = false;
    WorldPlacement at;
    Bounds local;
    // Whether it has any, and is drawn as they say.
    bool has_bounds = false;
    uint32_t instances = 0, segments = 0;
    // For each segment, its own binding of each resource bound per segment (segments x resources).
    std::vector<Bound> segment_bound;

    // Whether both may draw to the same pixels, by their bounds; one without bounds may draw anywhere.
    bool meets(const Prepared& o) const {
        return !has_bounds || !o.has_bounds ||
               (at.bmin.x <= o.at.bmax.x && o.at.bmin.x <= at.bmax.x && at.bmin.y <= o.at.bmax.y && o.at.bmin.y <= at.bmax.y);
    }
    // The textures that a render pass draws onto.
    RenderPassInfo onto(const Pass& pass) const {
        RenderPassInfo info;
        for (const Attachment& a : pass.color) info.colors.push_back({bound[a.resource].handle, a.load, a.clear});
        const uint32_t depth = pass.depth.resource;
        if (depth != kNone) info.depth = {bound[depth].handle, pass.depth.load, pass.depth.clear};
        const Bound& size = bound[pass.color.empty() ? depth : pass.color[0].resource];
        info.width = size.width;
        info.height = size.height;
        return info;
    }
};

// What the device gets as one render pass: passes that follow each other onto the same textures, and what is computed for them before.
struct Renderer::Together {
    std::vector<Call> computed, drawn;
    RenderPassInfo info;
    // What it uses, and in which ways.
    std::unordered_map<DeviceHandle, uint32_t> used;
    // Those whose depths are in it.
    std::vector<const Prepared*> deep;

    bool begun() const { return info.width != 0; }
    void begin(const RenderPassInfo& onto) {
        info = onto;
        std::vector<Use> uses;
        for (const Target& c : onto.colors) uses.push_back({c.texture, Access::Color});
        if (onto.depth.texture) uses.push_back({onto.depth.texture, Access::Depth});
        use(uses);
    }
    void use(std::span<const Use> uses) {
        for (const Use& u : uses) {
            uint32_t& ways = used[u.resource];
            if (!(ways & bit(u.access))) info.uses.push_back(u);
            ways |= bit(u.access);
        }
    }
    // Whether something would be written in it that is also used otherwise.
    bool clashes(std::span<const Use> uses) const {
        return std::any_of(uses.begin(), uses.end(), [&](const Use& u) {
            const auto here = used.find(u.resource);
            return here != used.end() && ((here->second | bit(u.access)) & kWrites);
        });
    }
    // Whether a pass of p goes on where this one ends: onto the same colours, and where it draws, the depth texture is still as p would clear it.
    bool takes(const Prepared& p, const RenderPassInfo& next) const {
        const auto goes_on = [](const Target& here, const Target& then) { return here.texture == then.texture && then.load == Load::Keep; };
        const auto cleared_alike = [](const Target& here, const Target& then) {
            return here.load == Load::Clear && then.load == Load::Clear && here.clear.x == then.clear.x;
        };
        return std::equal(info.colors.begin(), info.colors.end(), next.colors.begin(), next.colors.end(), goes_on) && info.depth.texture == next.depth.texture &&
               (!next.depth.texture || cleared_alike(info.depth, next.depth)) && std::none_of(deep.begin(), deep.end(), [&](const Prepared* o) { return o->meets(p); });
    }
};

DrawKey draw_key(const WorldPlacement& at, Id id, const order::Index& order) { return {at.layer, order.rank(id), id}; }

bool drawn_before(const DrawKey& a, const DrawKey& b) {
    if (a.screen != b.screen) return !a.screen;
    if (a.layer != b.layer) return a.layer < b.layer;
    if (a.rank != b.rank) return a.rank < b.rank;
    return a.id < b.id;
}

Renderer::Renderer(World& w, Device& d, const order::Index& order, const input::Picking* places)
    : w_(w), d_(d), order_(order), scene_(std::make_unique<GpuScene>(w, order, places)) {
    add_ready_made_makers(*scene_);
    scene_->image_here = [this](Id id, bool first) { return image_here(id, first); };
}

struct Renderer::Coming {
    enum class State { Asked, Working, Made, Failed } state = State::Asked;
    // What it is bound to, and the entities to be made again once it is on the device.
    Resource as;
    std::set<uint64_t> waiting;
    // Whether one of them was changed here, and where the first of them is.
    bool first = false;
    Vec3d at;
    // Whether another size of the picture is there already.
    bool replaces = false;
    // Whether nobody asks for it any more, so that no thread is to begin it.
    std::atomic<bool> unwanted = false;
    // The payload until a view makes it, how many bytes that will be, those, and what went wrong.
    std::shared_ptr<const PayloadBytes> payload;
    uint64_t bytes = 0;
    GpuData data;
    std::string error;
    // Where it goes on the device, and how much of it is there.
    PayloadGpu gpu;
    uint64_t sent = 0;
    uint64_t used = 0;
    // The device had none for it, so it is brought again after a while.
    bool no_memory = false;

    // Whether it goes to the device in one piece, and so waits for nothing larger.
    bool small() const { return bytes <= kPieceBytes; }
    bool begun() const { return state == State::Working || state == State::Made; }
    // What it takes of the room for what is made ahead.
    uint64_t ahead() const { return !small() && begun() && !(state == State::Working && unwanted) ? bytes : 0; }
    // What is small goes first, then the one that is there in part, then what shows nothing yet, then what was changed here, then the nearest to a place.
    using Turn = std::tuple<bool, bool, bool, bool, double>;
    Turn turn(const Vec2d& around) const { return {!small(), !sent, replaces, !first, std::hypot(at.x - around.x, at.y - around.y)}; }
    // Its address names it among what the loader has under way, as another renderer may have the same payload made.
    Hash128 name() const { return {uint64_t(reinterpret_cast<uintptr_t>(this)), 0}; }
};

// A pipeline, which the device compiles beside the steps where the world loads there, with all that takes.
struct Renderer::Compiled {
    ShaderEntry shader;
    Pipeline state;
    PipelineInfo from;
    DeviceHandle handle = kNoHandle;
    // Why the device can't make it.
    std::string failed;
    // Whether the device is done, and the entities to be drawn again then.
    bool done = false;
    std::set<uint64_t> waiting;
    uint64_t used = 0;

    // Held while the device compiles; without a renderer it is not to begin.
    std::mutex at_work;
    std::atomic<bool> unwanted = false;
    std::function<DeviceHandle()> take_in;
};

bool Renderer::PayloadKey::operator<(const PayloadKey& o) const {
    return std::tie(payload.hi, payload.lo, view, usage, halvings) < std::tie(o.payload.hi, o.payload.lo, o.view, o.usage, o.halvings);
}

bool Renderer::PayloadKey::same_picture(const PayloadKey& o) const {
    return halvings && o.halvings && std::tie(payload.hi, payload.lo, view, usage) == std::tie(o.payload.hi, o.payload.lo, o.view, o.usage);
}

bool Renderer::PersistentKey::operator<(const PersistentKey& o) const {
    return std::tie(element, description.hi, description.lo, name) < std::tie(o.element, o.description.hi, o.description.lo, o.name);
}

Renderer::~Renderer() {
    for (auto& [key, c] : pipelines_) c->unwanted = true;
    for (auto& [key, c] : pipelines_) {
        const std::lock_guard<std::mutex> g(c->at_work);
        c->take_in = nullptr;
        d_.destroy(c->handle);
    }
    for (auto* m : {&samplers_, &constants_})
        for (auto& [key, k] : *m) d_.destroy(k.handle);
    for (auto& [key, h] : persistent_) d_.destroy(h);
    for (auto& [key, g] : payload_data_) d_.destroy(g.kept.handle);
    for (auto& [key, c] : coming_) d_.destroy(c->gpu.kept.handle);
    for (const Pooled& p : pool_) d_.destroy(p.handle);
    for (SceneBuffer* b : {&scene_items_, &scene_elements_, &scene_order_, &scene_atlas_})
        for (DeviceHandle h : {b->handle, b->next}) d_.destroy(h);
    if (upload_buffer_) d_.destroy(upload_buffer_);
}

Hash128 Renderer::library_look(Id id) const {
    const model::Model* m = w_.get<model::Model>(id);
    return m && m->mesh ? models_look_ : Hash128{};
}

std::vector<Id> Renderer::visible(const ViewParams& view, const RenderOptions& options) {
    scene_->select_view(view.viewer);
    models_look_ = models_look(w_);
    std::vector<DrawKey> found;
    const auto look_at = [&](Id id, bool draws_it) {
        const WorldPlacement* at = scene_->drawn_at(id);
        if (!at || (options.only && id != options.only)) return;
        if (!scene_->draws(id, options.methods)) return;
        const auto shown = shown_.find(id.v);
        const bool drew = shown != shown_.end() && shown->second.description;
        // What a node is to draw, and never was drawn here by its description, shows its plain look until there is a picture.
        if (!drew && !draws_it && !scene_->belongs_here(id, options.methods)) return scene_->set_plain(id, true);
        const bool bounded = w_.has<Bounds>(id);
        if (!scene_->screen_entity(id) && !in_view(view, *at, bounded)) {
            if (collecting_near_ && (!bounded || collecting_near_->goes.overlaps({{at->bmin.x, at->bmin.y}, {at->bmax.x, at->bmax.y}}))) near_candidates_.push_back(id);
            return;
        }
        DrawKey key = draw_key(*at, id, order_);
        key.screen = scene_->screen_entity(id);
        found.push_back(key);
    };
    w_.query<const RenderDescription>().each([&](Id id, const RenderDescription&) { look_at(id, false); });
    // A model without one has the library's, also here while no picture of it is on its way from a node.
    w_.query<const model::Model>().without<RenderDescription>().each([&](Id id, const model::Model&) {
        if (library_look(id)) look_at(id, !w_.has<StreamSink>(id) || w_.has<RenderFailure>(id));
    });
    std::sort(found.begin(), found.end(), drawn_before);
    std::vector<Id> out;
    out.reserve(found.size());
    for (const DrawKey& e : found) out.push_back(e.id);
    return out;
}

DeviceHandle Renderer::persistent(Id element, Hash128 description, std::string_view name) const {
    auto it = persistent_.find({element.v, description, std::string(name)});
    return it == persistent_.end() ? kNoHandle : it->second;
}

RenderStats Renderer::stats() const {
    size_t made = 0;
    for (const auto& [key, c] : coming_) made += c->data.bytes.size();
    return {pool_.size(), pipelines_.size() + samplers_.size() + constants_.size(), payload_data_.size(), persistent_.size(), descriptions_.size(),
            shaders_.size(), made};
}

// What an empty hash names never comes.
void Renderer::note_missing(Hash128 h) {
    to_come_ |= h && !w_.payloads().has(h);
    loading_ |= w_.payloads().being_read(h);
}

std::shared_ptr<const Description> Renderer::description(Hash128 h, std::string& error) {
    auto it = descriptions_.find(h);
    if (it == descriptions_.end()) {
        std::optional<Description> d = get(w_, h, &error);
        if (!d) {
            note_missing(h);
            return nullptr;
        }
        it = descriptions_.emplace(h, CachedDescription{std::make_shared<const Description>(std::move(*d)), 0}).first;
    }
    it->second.used = rendering_;
    return it->second.d;
}

// The shader record and the code this device runs: the SPIR-V module, or each entry point's Metal source; all that isn't here is asked for at once.
const Renderer::ShaderEntry* Renderer::shader(Hash128 h, std::string& error) {
    auto it = shaders_.find(h);
    if (it != shaders_.end()) {
        it->second.used = rendering_;
        return &it->second;
    }
    std::optional<Shader> s = get_shader(w_, h, &error);
    if (!s) {
        note_missing(h);
        return nullptr;
    }
    ShaderEntry entry;
    std::vector<Hash128> wanted;
    if (d_.code() == Code::Spirv) wanted.push_back(s->spirv);
    else
        for (const EntryPoint& e : s->entries) wanted.push_back(e.msl);
    for (Hash128 code : wanted) {
        if (w_.payloads().fetch(code, w_.step_number())) entry.code.push_back(w_.payloads().share(code));
        else note_missing(code);
    }
    if (entry.code.size() < wanted.size()) {
        error = "the shader's code for this device is not here";
        return nullptr;
    }
    entry.shader = std::move(*s);
    entry.used = rendering_;
    return &shaders_.emplace(h, std::move(entry)).first->second;
}

std::vector<StageCode> Renderer::stages(const ShaderEntry& s, const Pipeline& pl) const {
    std::vector<StageCode> out;
    for (const std::string& name : {pl.vertex, pl.fragment, pl.compute}) {
        if (name.empty()) continue;
        const EntryPoint* e = find_entry(s.shader, name);
        size_t at = d_.code() == Code::Spirv ? 0 : size_t(e - s.shader.entries.data());
        const auto& code = *s.code[at];
        out.push_back({e->stage, name, std::span<const std::byte>(code.data(), code.size())});
    }
    return out;
}

uint64_t Renderer::upload(std::span<const std::byte> bytes) {
    uint64_t at = align_up(staged_.size(), d_.binding_alignment());
    staged_.resize(at + bytes.size());
    std::memcpy(staged_.data() + at, bytes.data(), bytes.size());
    return at;
}

bool Renderer::flush_uploads() {
    if (staged_.empty()) return true;
    if (staged_.size() > upload_capacity_) {
        if (upload_buffer_) d_.destroy(upload_buffer_);
        upload_capacity_ = std::max<uint64_t>(kInitialUpload, std::bit_ceil(staged_.size()));
        upload_buffer_ = d_.create_buffer({upload_capacity_, kUseUniform | kUseStorage | kUseUpload});
        if (!upload_buffer_) {
            upload_capacity_ = 0;
            return false;
        }
    }
    d_.write_buffer(upload_buffer_, 0, staged_);
    return true;
}

// A cached handle, made on first use; nothing is cached when the device cannot make it.
DeviceHandle Renderer::kept(std::map<std::string, Kept>& in, const std::string& key, const std::function<DeviceHandle()>& make) {
    auto it = in.find(key);
    if (it == in.end()) {
        DeviceHandle h = make();
        if (!h) return kNoHandle;
        it = in.emplace(key, Kept{h, 0}).first;
    }
    it->second.used = rendering_;
    return it->second.handle;
}

// One that an entity was last drawn with stays for when it is in view again.
void Renderer::sweep_pipelines() {
    std::erase_if(pipelines_, [&](const auto& e) {
        const bool idle = e.second.use_count() == 1 && rendering_ - e.second->used > kKeepRenderings;
        if (idle) d_.destroy(e.second->handle);
        return idle;
    });
}

void Renderer::sweep_payloads() {
    for (auto it = payload_data_.begin(); it != payload_data_.end();) {
        if (rendering_ - it->second.kept.used > kKeepRenderings) {
            d_.destroy(it->second.kept.handle);
            it = payload_data_.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(coming_, [&](const auto& e) { return e.second->state == Coming::State::Failed && rendering_ - e.second->used > kKeepRenderings; });
    std::erase_if(shown_, [&](const auto& e) { return !w_.alive(Id(e.first)); });
    std::erase_if(warmed_, [&](const auto& e) { return !w_.alive(Id(e.first)) || rendering_ - e.second.used > kKeepRenderings; });
}

DeviceHandle Renderer::persistent_resource(const Prepared& p, const std::string& name, const std::function<DeviceHandle()>& make) {
    PersistentKey key{p.id.v, p.hash, name};
    auto it = persistent_.find(key);
    if (it != persistent_.end()) return it->second;
    DeviceHandle h = make();
    if (h) persistent_.emplace(std::move(key), h);
    return h;
}

void Renderer::sweep_pool() {
    std::erase_if(pool_, [&](const Pooled& p) {
        bool idle = !p.busy && rendering_ - p.used > kKeepRenderings;
        if (idle) d_.destroy(p.handle);
        return idle;
    });
    for (Pooled& p : pool_) p.busy = false;
}

void Renderer::sweep_sources() {
    std::erase_if(descriptions_, [&](const auto& e) { return rendering_ - e.second.used > kKeepRenderings; });
    std::erase_if(shaders_, [&](const auto& e) { return rendering_ - e.second.used > kKeepRenderings; });
}

// Gone with the element, or with the description it no longer carries; never because it was off screen.
void Renderer::sweep_persistent() {
    for (auto it = persistent_.begin(); it != persistent_.end();) {
        Id id(it->first.element);
        const RenderDescription* rd = w_.alive(id) ? w_.get<RenderDescription>(id) : nullptr;
        const auto shown = shown_.find(id.v);
        if (rd && (rd->description == it->first.description || (shown != shown_.end() && shown->second.description == it->first.description))) {
            ++it;
            continue;
        }
        d_.destroy(it->second);
        it = persistent_.erase(it);
    }
}

void Renderer::sweep(std::map<std::string, Kept>& in) {
    for (auto it = in.begin(); it != in.end();) {
        if (rendering_ - it->second.used > kKeepRenderings) {
            d_.destroy(it->second.handle);
            it = in.erase(it);
        } else {
            ++it;
        }
    }
}

DeviceHandle Renderer::pooled(const Pooled& want) {
    for (Pooled& p : pool_) {
        if (p.busy || p.is_texture != want.is_texture) continue;
        bool same = want.is_texture ? (p.texture.width == want.texture.width && p.texture.height == want.texture.height &&
                                       p.texture.format == want.texture.format && p.texture.usage == want.texture.usage)
                                    : (p.buffer.bytes == want.buffer.bytes && p.buffer.usage == want.buffer.usage);
        if (!same) continue;
        p.busy = true;
        p.used = rendering_;
        return p.handle;
    }
    Pooled made = want;
    made.handle = want.is_texture ? d_.create_texture(want.texture) : d_.create_buffer(want.buffer);
    if (!made.handle) return kNoHandle;
    made.busy = true;
    made.used = rendering_;
    pool_.push_back(made);
    return made.handle;
}

DeviceHandle Renderer::zeroed_buffer(const BufferInfo& info) {
    DeviceHandle h = d_.create_buffer(info);
    if (h) d_.zero_buffer(h);
    return h;
}

DeviceHandle Renderer::zeroed_texture(const TextureInfo& info) {
    DeviceHandle h = d_.create_texture(info);
    if (h) d_.write_texture(h, std::vector<std::byte>(size_t(info.width) * info.height * bytes_per_pixel(info.format)));
    return h;
}

// What a segment without an image of its own binds where an image's goes: one transparent pixel.
DeviceHandle Renderer::placeholder_texture() {
    return kept(constants_, "placeholder texture", [&] { return zeroed_texture({1, 1, kWorkingFormat, kUseSampled}); });
}

// The payload that the resource's component field names on the entity; false when that is none, or one of a kind this device has no view for.
bool Renderer::payload_of(Id entity, const Resource& r, Hash128& h, std::string& error) const {
    if (!views_.find(r.world.view)) {
        error = "this device has no payload view " + r.world.view;
        return false;
    }
    const Store& s = w_.store();
    TypeId t = s.find_type(r.world.type);
    const void* v = t == kNoType ? nullptr : s.get(entity, t);
    const FieldInfo* f = v ? hash_field(s.type(t), r.world.field) : nullptr;
    if (f) std::memcpy(&h, static_cast<const std::byte*>(v) + f->offset, sizeof(h));
    if (f && h) return true;
    error = "the entity has no payload " + r.world.type + "." + r.world.field;
    return false;
}

// How often a picture's sides are halved until it goes to the device in one piece.
uint32_t Renderer::halvings_to_a_piece(const PayloadKey& key) const {
    const PayloadBytes* payload = w_.payloads().fetch(key.payload, w_.step_number());
    uint32_t halvings = 0;
    for (uint64_t bytes = payload ? views_.size(key.view, *payload) : 0; bytes > kPieceBytes; bytes /= 4) ++halvings;
    return halvings;
}

// What an entity asks for: its payload, and of a picture in the scene as many pixels as it shows. A size that is there or on its way will do while it has as many, or the picture is out of view, and not far more; while none is there, the one that is being made will.
Renderer::PayloadKey Renderer::asked(Id entity, const Resource& r, Hash128 payload, uint32_t usage, bool in_scene) const {
    PayloadKey key{payload, r.world.view, payload_usage(r, usage), {}};
    if (!in_scene || key.view != kImageView) return key;
    key.halvings = 0;
    const WorldPlacement* at = scene_->drawn_at(entity);
    if (!at || !view_) return key;
    ViewParams size_view = *view_;
    if (scene_->screen_entity(entity)) size_view.zoom = 1;
    const double halvings = halvings_shown(size_view, *at);
    const bool shown = scene_->screen_entity(entity) || in_view(*view_, *at, w_.has<Bounds>(entity));
    const auto first_of = [&](const auto& sizes, auto&& fits) {
        auto size = sizes.lower_bound(key);
        while (size != sizes.end() && size->first.same_picture(key) && !fits(*size)) ++size;
        return size != sizes.end() && size->first.same_picture(key) ? size->first.halvings : std::nullopt;
    };
    const auto will_do = [&](const auto& size) {
        const uint32_t has = *size.first.halvings;
        return (has <= halvings || !shown) && halvings < has + kSpareHalvings;
    };
    const bool empty = !first_of(payload_data_, [](const auto&) { return true; });
    std::optional<uint32_t> size = first_of(payload_data_, will_do);
    if (!size) size = first_of(coming_, will_do);
    if (!size && empty) size = first_of(coming_, [](const auto& coming) { return coming.second->begun(); });
    if (!size && empty && !shown) size = std::max(uint32_t(halvings), halvings_to_a_piece(key));
    key.halvings = size.value_or(uint32_t(halvings));
    return key;
}

// The payload on the device; of a picture the sharpest size there is, if not the one that is asked for.
Renderer::PayloadGpu* Renderer::there(PayloadKey key) {
    auto it = payload_data_.find(key);
    if (it != payload_data_.end()) return &it->second;
    if (key.halvings) key.halvings = 0;
    it = payload_data_.lower_bound(key);
    return it != payload_data_.end() && it->first.same_picture(key) ? &it->second : nullptr;
}

// The payload among those on their way to the device; null while it isn't here itself.
std::shared_ptr<Renderer::Coming> Renderer::ask_for(Id entity, const Resource& r, const PayloadKey& key) {
    if (const auto known = coming_.find(key); known != coming_.end()) return known->second;
    const PayloadBytes* bytes = w_.payloads().fetch(key.payload, w_.step_number());
    if (!bytes) return nullptr;
    auto c = std::make_shared<Coming>();
    c->as = r;
    c->payload = w_.payloads().share(key.payload);
    c->bytes = views_.size(key.view, *bytes) >> 2 * key.halvings.value_or(0);
    c->replaces = there(key);
    if (const WorldPlacement* at = scene_->drawn_at(entity)) c->at = at->pos;
    return coming_[key] = c;
}

// Whether the payload is on the device; one that isn't is brought there in its turn, and whoever asked is made again then.
OnDevice Renderer::on_device(Id entity, const Resource& r, const PayloadKey& key, bool first, std::string& error) {
    using State = Coming::State;
    if (const auto there = payload_data_.find(key); there != payload_data_.end()) {
        there->second.kept.used = rendering_;
        return OnDevice::All;
    }
    const std::shared_ptr<Coming> c = ask_for(entity, r, key);
    if (!c) {
        to_come_ = true;
        loading_ |= w_.payloads().being_read(key.payload);
        return OnDevice::Coming;
    }
    if (!c->no_memory) c->used = rendering_;
    c->first |= first || (c->small() && entity == turn_);
    if (c->state == State::Asked && (c->first || Clock::now() < making_.until)) make_ahead(key, c);
    // What is small waits for nothing larger, and for no time either when it was changed here or has waited longest.
    const bool in_time = Clock::now() < making_.until && (c->small() || !sending_);
    if (c->state == State::Made && (in_time || (c->small() && c->first)) && send(key, c, making_.until)) return OnDevice::All;
    if (c->state == State::Failed) {
        error = c->error;
        return OnDevice::Never;
    }
    if (c->small() && !in_time) late_.try_emplace(entity.v, rendering_);
    c->waiting.insert(entity.v);
    to_come_ = loading_ = true;
    return OnDevice::Coming;
}

// Whether one of the entities that wait for the payload still names it.
bool Renderer::wanted(const PayloadKey& key, const Coming& c) const {
    return std::any_of(c.waiting.begin(), c.waiting.end(), [&](uint64_t v) {
        Hash128 h;
        std::string error;
        if (!w_.alive(Id(v)) || !payload_of(Id(v), c.as, h, error) || h != key.payload) return false;
        return !key.halvings || asked(Id(v), c.as, h, key.usage, true).halvings == key.halvings;
    });
}

// Has all that wait for it made again.
void Renderer::tell(const Coming& c) {
    for (uint64_t v : c.waiting) scene_->make_next(Id(v));
}

// Gives the turn to the entity that has found no time for longest, of those that still wait for something small.
void Renderer::give_turn() {
    turn_ = {};
    if (late_.empty()) return;
    std::unordered_map<uint64_t, uint64_t> still;
    for (const auto& [key, c] : coming_) {
        if (!c->small()) continue;
        for (const uint64_t v : c->waiting)
            if (const auto late = late_.find(v); late != late_.end() && w_.alive(Id(v))) still.insert(*late);
    }
    late_ = std::move(still);
    const auto longest = std::ranges::min_element(late_, {}, [](const auto& late) { return late.second; });
    if (longest == late_.end()) return;
    turn_ = Id(longest->first);
    late_.erase(longest);
}

// Sends what is made until the time is up, first what is small, and has more made while there is room and time; at least one of each, in their turn.
void Renderer::bring_payloads(Clock::time_point until) {
    std::vector<std::pair<Coming::Turn, const PayloadKey*>> small, large, asked;
    ahead_ = 0;
    for (const auto& [key, c] : coming_) {
        if (c->replaces && c->state == Coming::State::Working) c->unwanted = !wanted(key, *c);
        ahead_ += c->ahead();
        if (c->state == Coming::State::Made) (c->small() ? small : large).push_back({c->turn(making_.around), &key});
        if (c->state == Coming::State::Asked) asked.push_back({c->turn(making_.around), &key});
    }
    const auto in_turn = [&](auto& turns, auto&& bring) {
        std::make_heap(turns.begin(), turns.end(), std::greater<>());
        for (; !turns.empty(); turns.pop_back()) {
            std::pop_heap(turns.begin(), turns.end(), std::greater<>());
            const PayloadKey key = *turns.back().second;
            const std::shared_ptr<Coming> c = coming_.at(key);
            if (wanted(key, *c)) {
                if (!bring(key, c)) return;
            } else {
                tell(*c);
                d_.destroy(c->gpu.kept.handle);
                let_go(key);
            }
        }
    };
    const auto send_in_time = [&](const PayloadKey& key, const std::shared_ptr<Coming>& c) {
        send(key, c, until);
        return Clock::now() < until;
    };
    in_turn(small, send_in_time);
    in_turn(large, send_in_time);
    in_turn(asked, [&](const PayloadKey& key, const std::shared_ptr<Coming>& c) { return make_ahead(key, c) && Clock::now() < until; });
}

// Has a view make it, beside the steps where the world loads there, unless nobody wants it by then; false while a display's pictures made ahead leave no room for it.
bool Renderer::make_ahead(const PayloadKey& key, const std::shared_ptr<Coming>& c) {
    const bool limited = making_.until != Clock::time_point::max() && !c->small();
    if (limited && ahead_ && ahead_ + c->bytes > kMadeAhead) return false;
    c->state = Coming::State::Working;
    ahead_ += c->ahead();
    const auto work = [c, view = key.view, halvings = key.halvings.value_or(0), make = *views_.find(key.view), bytes = std::exchange(c->payload, nullptr)]() -> Loader::Done {
        const auto ask_again = [c, bytes](World&) {
            c->payload = bytes;
            c->state = Coming::State::Asked;
            c->unwanted = false;
        };
        if (c->unwanted) return {ask_again, 0};
        auto data = std::make_shared<GpuData>();
        data->halvings = halvings;
        std::string error;
        bool ok = Loader::worked([&] { return make(*bytes, *data, error); }, error);
        if (ok && data->kind != c->as.kind) {
            ok = false;
            error = "payload view " + view + " does not make a " + (c->as.kind == Kind::Texture ? "texture" : "buffer");
        }
        const auto finish = [c, data, ok, error](World& w) {
            c->state = ok ? Coming::State::Made : Coming::State::Failed;
            c->data = std::move(*data);
            c->bytes = c->data.bytes.size();
            c->error = error;
            for (uint64_t v : c->waiting) w.payloads().reach(Id(v));
        };
        return {finish, data->bytes.size()};
    };
    const std::shared_ptr<Loader>& loader = w_.payloads().loader;
    if (loader && key.view != kBytesView) loader->compute(c->name(), {}, work);
    else work().finish(w_);
    return true;
}

// Sends at least a piece, and more until the time is up; true once the device has all of it, and those that wait for it are made next.
bool Renderer::send(const PayloadKey& key, const std::shared_ptr<Coming>& c, Clock::time_point until) {
    PayloadGpu& gpu = c->gpu;
    if (!gpu.kept.handle) gpu = make_payload(c->data, key.usage);
    if (gpu.kept.handle) {
        const std::span<const std::byte> all = c->data.bytes;
        const uint64_t row = gpu.width ? uint64_t(gpu.width) * bytes_per_pixel(gpu.format) : 1;
        const uint64_t most = c->small() ? all.size() : std::max(row, kPieceBytes / row * row);
        do {
            const std::span<const std::byte> piece = all.subspan(c->sent, std::min<uint64_t>(all.size() - c->sent, most));
            if (gpu.width) d_.write_rows(gpu.kept.handle, uint32_t(c->sent / row), piece);
            else d_.write_buffer(gpu.kept.handle, c->sent, piece);
            c->sent += piece.size();
        } while (c->sent < all.size() && Clock::now() < until);
        if (c->sent < all.size()) {
            sending_ = c;
            return false;
        }
        gpu.kept.used = rendering_;
        payload_data_.emplace(key, gpu);
        let_go(key);
    } else {
        ahead_ -= c->ahead();
        c->state = Coming::State::Failed;
        c->no_memory = true;
        c->data = {};
        c->error = "the device could not hold the payload " + c->as.world.type + "." + c->as.world.field;
    }
    tell(*c);
    return gpu.kept.handle != kNoHandle;
}

// Takes it from those on their way; a copy in memory that is large, or that another thread made, is given back beside the steps, as that takes long.
void Renderer::let_go(const PayloadKey& key) {
    const auto at = coming_.find(key);
    const std::shared_ptr<Coming> c = at->second;
    ahead_ -= c->ahead();
    if (c == sending_) sending_ = nullptr;
    const bool made_beside = key.view != kBytesView && !c->data.bytes.empty();
    coming_.erase(at);
    if (const std::shared_ptr<Loader>& loader = w_.payloads().loader; loader && (made_beside || c->data.bytes.size() > kPieceBytes))
        loader->encode(c->name(), {}, [c] {
            c->data = {};
            return Loader::Done{[c](World&) {}, 0};
        });
}

// Whether the payload that the entity names for it is on the device, of a picture any size; asked for if it isn't.
OnDevice Renderer::payload_here(Id entity, const Resource& r, uint32_t usage, bool in_scene, bool first, std::string& error) {
    Hash128 h;
    if (!is_world(r, Source::Payload)) return OnDevice::All;
    if (!payload_of(entity, r, h, error)) return OnDevice::Never;
    const PayloadKey key = asked(entity, r, h, usage, in_scene);
    const OnDevice now = on_device(entity, r, key, first, error);
    return there(key) ? OnDevice::All : now;
}

// The same for an image's pixels; why they never come is said on the entity.
OnDevice Renderer::image_here(Id entity, bool first) {
    const WorldPlacement* at = view_ ? scene_->drawn_at(entity) : nullptr;
    if (scene_->uses_distances() && at && !scene_->screen_entity(entity) && !in_view(*view_, *at, w_.has<Bounds>(entity))) return OnDevice::Coming;
    std::string error;
    const std::shared_ptr<const Description> d = description(scene_description_, error);
    if (!d) return OnDevice::All;
    OnDevice out = OnDevice::All;
    for (const Resource& r : d->resources) out = std::max(out, payload_here(entity, r, kUseSampled, true, first, error));
    if (out != OnDevice::Coming && !scene_->has_own_look(entity)) model::tell_of_file(w_, entity, out == OnDevice::All ? std::string() : cant_be_drawn(error));
    return out;
}

// Whether all the payloads that one component names are on the device; each that isn't is asked for at once.
bool Renderer::component_here(const Prepared& p, const std::string& type) {
    const bool first = scene_->changed_here(p.id, type);
    std::string error;
    bool all = true;
    for (size_t i = 0; i < p.d->resources.size(); ++i)
        if (const Resource& r = p.d->resources[i]; r.world.type == type) all &= payload_here(p.id, r, p.usage[i], false, first, error) != OnDevice::Coming;
    return all;
}

// The payload a component field of the entity names, through a view, on the device once per payload, view and usage; until it and those that change with it can be, another size of the picture or the one drawn before.
bool Renderer::bind_payload(Id entity, const Resource& r, bool all_here, uint32_t usage, bool in_scene, Bound& b, std::string& error) {
    Hash128& shown = shown_[entity.v].payloads[r.name];
    Hash128 h;
    if (!payload_of(entity, r, h, error)) {
        shown = {};
        return false;
    }
    const Payloads::For look(w_.payloads(), entity);
    PayloadKey key = asked(entity, r, h, usage, in_scene);
    const OnDevice now = all_here ? on_device(entity, r, key, scene_->changed_here(entity, r.world.type), error) : OnDevice::Coming;
    PayloadGpu* gpu = all_here ? there(key) : nullptr;
    if (!gpu && now == OnDevice::Never) return false;
    if (!gpu) {
        key.payload = shown;
        gpu = there(key);
    }
    if (!gpu) {
        error = "the payload " + r.world.type + "." + r.world.field + " is not here yet";
        return false;
    }
    shown = key.payload;
    gpu->kept.used = rendering_;
    b.handle = gpu->kept.handle;
    b.size = gpu->size;
    b.width = gpu->width;
    b.height = gpu->height;
    b.format = gpu->format;
    return true;
}

// A texture or a buffer for what a view made, with nothing in it yet.
Renderer::PayloadGpu Renderer::make_payload(GpuData& data, uint32_t usage) {
    PayloadGpu out;
    out.format = data.format;
    if (data.kind == Kind::Texture) {
        if (data.width > d_.limits().texture_size || data.height > d_.limits().texture_size) return out;
        out.kept.handle = d_.create_texture({data.width, data.height, data.format, usage});
        out.width = data.width;
        out.height = data.height;
        return out;
    }
    data.bytes.resize(align_up(std::max<size_t>(data.bytes.size(), 1), kWorldDataAlign));
    out.size = data.bytes.size();
    out.kept.handle = d_.create_buffer({out.size, usage | kUseStorage | kUseUpload});
    return out;
}

// Raw component bytes are bound as they are, so every parameter reading them must lay them out as C++ does.
std::string Renderer::check_component_binds(const Prepared& p, uint32_t index, const TypeInfo& t) const {
    for (const Pass& pass : p.d->passes)
        for (const Command& c : pass.commands)
            for (const Bind& b : c.binds)
                if (b.resource == index)
                    if (std::string e = check_component_layout(*find_param(*p.shaders[c.pipeline], b.param), t); !e.empty()) return e;
    return {};
}

// Whether the scene's buffer holds so many bytes. One that is nearly full is taken over by a larger one: some of what it holds in each frame, and the more, the faster it fills. The last one, where there is to be one, takes over from one of a third of its size at most.
bool Renderer::make_room(SceneBuffer& b, uint64_t bytes, uint64_t last) {
    bytes = align_up(std::max<uint64_t>(bytes, 1), kWorldDataAlign);
    if (b.next && bytes > b.next_capacity) d_.destroy(std::exchange(b.next, kNoHandle));
    if (!b.next && bytes > b.capacity / 8 * 7 && (!last || b.capacity < last)) {
        b.next_capacity = std::max<uint64_t>(kLeastSceneBuffer, align_up(bytes + bytes / 2, kWorldDataAlign));
        if (last && b.next_capacity > last / 3) b.next_capacity = align_up(last, kWorldDataAlign);
        b.next = d_.create_buffer({b.next_capacity, kUseStorage});
        b.copied = 0;
    }
    if (b.next) {
        const uint64_t some = std::max(kCopiedPerFrame, kCopiedPerNewByte * (bytes - std::min(bytes, b.bytes)));
        const uint64_t end = bytes > b.capacity ? b.bytes : std::min(b.bytes, b.copied + some);
        if (end > b.copied) d_.copy_buffer(b.handle, b.next, b.copied, end - b.copied);
        b.copied = std::max(b.copied, end);
        if (b.copied >= b.bytes) {
            d_.destroy(b.handle);
            b.handle = std::exchange(b.next, kNoHandle);
            b.capacity = b.next_capacity;
        }
    }
    if (bytes > b.capacity) return false;
    b.bytes = bytes;
    return true;
}

bool Renderer::sync_scene(std::string& error) {
    GpuScene& s = *scene_;
    const bool room = make_room(scene_items_, s.items().size() * sizeof(Item)) && make_room(scene_elements_, s.elements().size() * sizeof(ElementData)) &&
                      make_room(scene_order_, s.order().size() * sizeof(uint32_t)) && make_room(scene_atlas_, uint64_t(s.atlas().end()) * sizeof(Texel), s.atlas().last_buffer());
    if (!room) {
        error = "the device could not hold the scene's items, records, order or atlas";
        return false;
    }
    const auto write = [&](const SceneBuffer& b, uint64_t at, std::span<const std::byte> bytes) {
        if (bytes.empty()) return;
        d_.write_buffer(b.handle, at, bytes);
        if (b.next && at < b.copied) d_.write_buffer(b.next, at, bytes);
    };
    for (auto [first, end] : s.take_items_written()) write(scene_items_, first * sizeof(Item), std::as_bytes(std::span(s.items()).subspan(first, end - first)));
    for (auto [first, end] : s.take_elements_written())
        write(scene_elements_, first * sizeof(ElementData), std::as_bytes(std::span(s.elements()).subspan(first, end - first)));
    for (auto [first, end] : s.take_order_written()) write(scene_order_, first * sizeof(uint32_t), std::as_bytes(std::span(s.order()).subspan(first, end - first)));
    for (const Written& w : s.atlas().take_written()) write(scene_atlas_, w.at * sizeof(Texel), std::as_bytes(std::span(w.texels)));
    return true;
}

bool Renderer::bind_world(Prepared& p, uint32_t index, const Resource& r, uint32_t usage, std::string& error) {
    Bound& b = p.bound[index];
    auto stage = [&](std::vector<std::byte> bytes) {
        b.offset = upload(bytes);
        b.size = bytes.size();
        b.staged = true;
    };
    auto scene_buffer = [&](const SceneBuffer& s) {
        b.handle = s.handle;
        b.size = s.bytes;
        return true;
    };
    switch (r.world.source) {
    case Source::Target:
        b.handle = target_.texture;
        return true;
    case Source::View:
    case Source::Time:
        return true; // staged once per rendering, see render()
    case Source::Element: {
        ElementData e = element_data(p.id, p.at, p.local);
        e.id[2] = scene_->screen_entity(p.id) ? 1u : 0u;
        stage(padded(&e, sizeof(e)));
        return true;
    }
    case Source::Component: {
        const Store& s = w_.store();
        TypeId t = s.find_type(r.world.type);
        const void* v = t == kNoType ? nullptr : s.get(p.id, t);
        if (!v) {
            error = "the element has no component " + r.world.type;
            return false;
        }
        if (std::string e = check_component_binds(p, index, s.type(t)); !e.empty()) {
            error = e;
            return false;
        }
        stage(padded(v, s.type(t).size));
        return true;
    }
    case Source::Payload:
        if (p.d->scope == Scope::Element) {
            const bool here = component_here(p, r.world.type);
            // Until then it is drawn with those before, whose shape may lie outside the bounds.
            p.has_bounds &= here;
            return bind_payload(p.id, r, here, usage, false, b, error);
        }
        if (r.kind != Kind::Texture) {
            error = "payload '" + r.name + "' is bound per segment, which only textures are";
            return false;
        }
        b.handle = placeholder_texture();
        b.width = b.height = 1;
        if (!b.handle) error = "the device could not make a placeholder for '" + r.name + "'";
        return b.handle != kNoHandle;
    case Source::Instances: return scene_buffer(scene_items_);
    case Source::Elements: return scene_buffer(scene_elements_);
    case Source::Order: return scene_buffer(scene_order_);
    case Source::Atlas: return scene_buffer(scene_atlas_);
    case Source::Segments: {
        std::vector<uint32_t> ranges;
        for (const Segment& s : segments_) ranges.insert(ranges.end(), {s.begin, s.end});
        stage(padded(ranges.data(), ranges.size() * sizeof(uint32_t)));
        return true;
    }
    case Source::Counts: {
        SceneData counts{p.instances, p.segments, uint32_t(scene_->elements().size()), 0};
        stage(padded(&counts, sizeof(counts)));
        return true;
    }
    case Source::TextureSource:
        error = "texture sources are not built yet";
        return false;
    }
    error = "unknown world source";
    return false;
}

void Renderer::resource_usage(Prepared& p) {
    const Description& d = *p.d;
    p.usage.assign(d.resources.size(), 0);
    for (const Pass& pass : d.passes) {
        for (const Attachment& a : pass.color) p.usage[a.resource] |= kUseAttachment;
        if (pass.depth.resource != kNone) p.usage[pass.depth.resource] |= kUseAttachment;
        for (const Command& c : pass.commands) {
            const Shader* s = p.shaders[c.pipeline];
            for (const Bind& b : c.binds) p.usage[b.resource] |= usage_of(find_param(*s, b.param)->kind);
            if (c.indices != kNone) p.usage[c.indices] |= kUseIndex;
            if (c.indirect != kNone) p.usage[c.indirect] |= kUseIndirect;
        }
    }
}

bool Renderer::bind_resources(Prepared& p, uint32_t width, uint32_t height, std::string& error) {
    const Description& d = *p.d;
    resource_usage(p);
    p.bound.assign(d.resources.size(), Bound{});
    uint64_t total = 0;
    for (uint32_t i = 0; i < d.resources.size(); ++i) {
        const Resource& r = d.resources[i];
        Bound& b = p.bound[i];
        b.format = r.format;
        if (r.kind == Kind::Texture) {
            b.width = is_world(r, Source::Target) ? width : extent(r.extent.width, r.extent.relative, width);
            b.height = is_world(r, Source::Target) ? height : extent(r.extent.height, r.extent.relative, height);
        }
        if (r.origin == Origin::World) {
            if (!bind_world(p, i, r, p.usage[i], error)) return false;
            continue;
        }
        if (!fits(p, i, total, error)) return false;
        std::string key = hex(p.hash) + "/" + r.name;
        if (r.kind == Kind::Sampler) {
            b.handle = kept(samplers_, std::to_string(int(r.filter)) + "/" + std::to_string(int(r.address)),
                            [&] { return d_.create_sampler({r.filter, r.address}); });
        } else if (r.origin == Origin::Constant) {
            std::vector<std::byte> bytes = padded(r.data.data(), r.data.size());
            b.size = bytes.size();
            b.handle = kept(constants_, key, [&] {
                DeviceHandle buf = d_.create_buffer({bytes.size(), p.usage[i] | kUseUpload});
                d_.write_buffer(buf, 0, bytes);
                return buf;
            });
        } else if (r.kind == Kind::Texture) {
            TextureInfo t{b.width, b.height, r.format, p.usage[i]};
            b.handle = r.origin == Origin::Persistent ? persistent_resource(p, r.name, [&] { return zeroed_texture(t); }) : pooled({{}, t, true});
        } else {
            BufferInfo info{std::max<uint64_t>(buffer_bytes(r, p.instances, p.segments), kWorldDataAlign), p.usage[i]};
            b.size = info.bytes;
            b.handle = r.origin == Origin::Persistent ? persistent_resource(p, r.name, [&] { return zeroed_buffer(info); }) : pooled({info, {}, false});
        }
        if (!b.handle) {
            error = "the device could not make '" + r.name + "'";
            return false;
        }
    }
    return true;
}

// Each image segment binds its own element's payload or a node's picture of it; one whose payload cannot be had is refused and shows nothing.
void Renderer::bind_segment_payloads(Prepared& p, std::vector<Refusal>& refused) {
    const Description& d = *p.d;
    size_t n = d.resources.size();
    p.segment_bound.assign(size_t(p.segments) * n, Bound{});
    for (uint32_t s = 0; s < p.segments; ++s)
        for (uint32_t i = 0; i < n; ++i) {
            if (!is_world(d.resources[i], Source::Payload)) continue;
            Bound& b = p.segment_bound[s * n + i];
            b = p.bound[i];
            const Id id = segments_[s].image;
            const WorldPlacement* at = view_ && id ? scene_->drawn_at(id) : nullptr;
            if (scene_->uses_distances() && at && !scene_->screen_entity(id) && !in_view(*view_, *at, w_.has<Bounds>(id))) continue;
            std::string error;
            loading_ = false;
            if (const NodePicture* picture = scene_->picture(segments_[s].image)) {
                b.handle = picture->texture;
            } else if (segments_[s].image && !bind_payload(segments_[s].image, d.resources[i], true, p.usage[i], true, b, error)) {
                b = p.bound[i];
                refused.push_back({segments_[s].image, error, loading_});
            }
        }
}

// Counts, bound ranges and attachments within what the device runs, checked before anything is recorded.
bool Renderer::check_commands(const Prepared& p, uint32_t width, uint32_t height, std::string& error) const {
    const Description& d = *p.d;
    Limits limits = d_.limits();
    auto refuse = [&](const Pass& pass, const std::string& why) {
        error = "pass '" + pass.name + "' " + why;
        return false;
    };
    for (const Pass& pass : d.passes) {
        for (const Attachment& a : pass.color) {
            const Bound& first = p.bound[pass.color.empty() ? pass.depth.resource : pass.color[0].resource];
            if (p.bound[a.resource].width != first.width || p.bound[a.resource].height != first.height) return refuse(pass, "has attachments of different sizes");
        }
        for (const Command& c : pass.commands) {
            uint32_t n[3];
            for (int i = 0; i < 3; ++i) n[i] = resolve(c.count[i], {width, height, p.instances, p.segments});
            if (c.action == Action::Dispatch) {
                for (int i = 0; i < 3; ++i)
                    if (n[i] > limits.dispatch[i]) return refuse(pass, "dispatches more groups than this device runs");
            } else if (n[0] > kMaxDrawCount || n[1] > kMaxDrawCount) {
                return refuse(pass, "draws more than " + std::to_string(kMaxDrawCount) + " at once");
            }
            if (c.action == Action::DrawIndexed && c.indirect == kNone && uint64_t(n[0]) * kIndexBytes > p.bound[c.indices].size)
                return refuse(pass, "draws more indices than its index buffer holds");
            uint64_t commands = c.per_segment ? std::max(p.segments, 1u) : 1;
            if (c.indirect != kNone && c.indirect_offset + indirect_bytes(c.action) * commands > p.bound[c.indirect].size)
                return refuse(pass, "reads indirect counts past the end of their buffer");
            for (const Bind& b : c.binds)
                if (!range_fits(find_param(*p.shaders[c.pipeline], b.param)->kind, p.bound[b.resource].size, limits))
                    return refuse(pass, "binds '" + d.resources[b.resource].name + "' as a range larger than this device binds");
        }
    }
    return true;
}

// Whether a resource the description makes fits this device, and all of them the memory one description may take.
bool Renderer::fits(const Prepared& p, uint32_t index, uint64_t& total, std::string& error) const {
    const Resource& r = p.d->resources[index];
    const Bound& b = p.bound[index];
    Limits limits = d_.limits();
    uint64_t bytes = 0;
    if (r.kind == Kind::Texture) {
        if (b.width > limits.texture_size || b.height > limits.texture_size) {
            error = "texture '" + r.name + "' is larger than this device's " + std::to_string(limits.texture_size) + " pixels";
            return false;
        }
        bytes = uint64_t(b.width) * b.height * bytes_per_pixel(r.format);
    } else if (r.kind == Kind::Buffer) {
        bytes = r.origin == Origin::Constant ? r.data.size() : buffer_bytes(r, p.instances, p.segments);
        if (bytes > limits.buffer_bytes) {
            error = "buffer '" + r.name + "' is larger than this device's buffers";
            return false;
        }
    }
    total += bytes;
    if (total > kMaxDescriptionBytes) {
        error = "the description needs more than " + std::to_string(kMaxDescriptionBytes >> 20) + " MB of GPU memory";
        return false;
    }
    return true;
}

// Has the device compile it, and reaches the entity once it has.
void Renderer::compile(const std::shared_ptr<Compiled>& c, Id entity) {
    if (c->done || !c->waiting.insert(entity.v).second) return;
    const auto work = [c, &device = d_]() -> Loader::Done {
        const std::lock_guard<std::mutex> g(c->at_work);
        const auto make = [&] {
            c->take_in = device.compile_pipeline(c->from, &c->failed);
            return true;
        };
        if (!c->unwanted) Loader::worked(make, c->failed);
        return {[c](World& w) {
                    c->done = true;
                    for (uint64_t v : std::exchange(c->waiting, {}))
                        if (v) w.payloads().reach(Id(v));
                },
                0};
    };
    // Its address names it among what is under way, as another renderer may have the same compiled.
    if (Payloads& payloads = w_.payloads(); payloads.loader) payloads.loader->compile({uint64_t(reinterpret_cast<uintptr_t>(c.get())), 0}, entity, work);
    else work().finish(w_);
}

// Each that a pass draws with, all asked for at once; false while one is still being compiled or can't be.
bool Renderer::make_pipelines(Prepared& p, std::string& error) {
    const Description& d = *p.d;
    p.pipelines.assign(d.pipelines.size(), kNoHandle);
    bool still_compiling = false;
    for (const Pass& pass : d.passes) {
        std::vector<Format> colors;
        for (const Attachment& a : pass.color) colors.push_back(d.resources[a.resource].format);
        bool depth = pass.depth.resource != kNone;
        for (const Command& c : pass.commands) {
            const Pipeline& pl = d.pipelines[c.pipeline];
            const ShaderEntry* s = shader(pl.shader, error);
            if (!s) return false;
            std::string key = hex(pl.shader) + "/" + pl.vertex + "/" + pl.fragment + "/" + pl.compute + "/" + std::to_string(int(pl.topology)) +
                              std::to_string(int(pl.blend)) + std::to_string(int(pl.cull)) + std::to_string(int(pl.depth)) + "/" +
                              std::to_string(depth);
            for (Format f : colors) key += "/" + std::to_string(int(f));
            // One that failed is kept too, as it would fail again in every frame.
            std::shared_ptr<Compiled>& made = pipelines_[key];
            if (!made) {
                made = std::make_shared<Compiled>();
                made->shader = *s;
                made->state = pl;
                made->from = {&made->shader.shader, stages(made->shader, pl), &made->state, colors, depth};
            }
            made->used = rendering_;
            compile(made, p.asks);
            p.compiled.push_back(made);
            if (made->done && made->take_in) made->handle = std::exchange(made->take_in, nullptr)();
            if (made->done && !made->handle) {
                error = "pipeline: " + made->failed;
                return false;
            }
            still_compiling |= !made->done;
            p.pipelines[c.pipeline] = made->handle;
        }
    }
    if (still_compiling) {
        to_come_ = loading_ = true;
        error = "its shader is still being compiled";
    }
    return !still_compiling;
}

// The description's shaders, when this device can run them as it uses them; what isn't here of all of them is asked for at once.
bool Renderer::find_shaders(Prepared& p, std::string& error) {
    if (std::string missing = missing_features(features(*p.d), d_.features()); !missing.empty()) {
        error = "this device lacks " + missing;
        return false;
    }
    p.shaders.assign(p.d->pipelines.size(), nullptr);
    bool all = true;
    for (uint32_t i = 0; i < p.d->pipelines.size(); ++i) {
        const ShaderEntry* s = shader(p.d->pipelines[i].shader, error);
        if (!s) {
            all = false;
            continue;
        }
        p.shaders[i] = &s->shader;
        if (std::string e = check_use(*p.d, i, *p.shaders[i]); !e.empty()) {
            error = e;
            return false;
        }
    }
    if (!all) return false;
    if (std::string e = check_access(*p.d, p.shaders); !e.empty()) {
        error = e;
        return false;
    }
    return true;
}

// What every description goes through once its own data is known: features, shaders, resources, counts, pipelines; a payload on its way holds up no compile.
bool Renderer::prepare_described(Prepared& p, uint32_t width, uint32_t height, std::string& error) {
    if (!find_shaders(p, error)) return false;
    const bool bound = bind_resources(p, width, height, error) && check_commands(p, width, height, error);
    p.has_code = (bound || to_come_) && make_pipelines(p, error);
    return bound && p.has_code;
}

bool Renderer::prepare(Id id, Hash128 with, Prepared& p, uint32_t width, uint32_t height, std::string& error) {
    p.id = p.asks = id;
    p.hash = with;
    p.at = *scene_->drawn_at(id);
    if (const Bounds* b = w_.get<Bounds>(id)) {
        p.local = *b;
        p.has_bounds = !scene_->screen_entity(id);
    }
    p.d = description(p.hash, error);
    if (!p.d) return false;
    if (p.d->scope != Scope::Element) {
        error = "an instances description draws the GPU scene, not one element";
        return false;
    }
    return prepare_described(p, width, height, error);
}

void Renderer::touch_look(const Shown& shown) {
    const auto desc = descriptions_.find(shown.description);
    if (desc != descriptions_.end()) {
        desc->second.used = rendering_;
        for (const Pipeline& p : desc->second.d->pipelines)
            if (const auto s = shaders_.find(p.shader); s != shaders_.end()) s->second.used = rendering_;
        for (const Resource& r : desc->second.d->resources) {
            if (r.kind == Kind::Sampler) {
                const auto s = samplers_.find(std::to_string(int(r.filter)) + "/" + std::to_string(int(r.address)));
                if (s != samplers_.end()) s->second.used = rendering_;
            } else if (r.origin == Origin::Constant) {
                const auto c = constants_.find(hex(shown.description) + "/" + r.name);
                if (c != constants_.end()) c->second.used = rendering_;
            }
        }
    }
    for (const auto& p : shown.pipelines) p->used = rendering_;
    for (const auto& [name, h] : shown.payloads) {
        const PayloadKey first{h, {}, 0, {}};
        for (auto p = payload_data_.lower_bound(first); p != payload_data_.end() && p->first.payload == h; ++p) p->second.kept.used = rendering_;
        for (auto p = coming_.lower_bound(first); p != coming_.end() && p->first.payload == h; ++p) p->second->used = rendering_;
    }
}

void Renderer::warm_near(const ViewParams& view, const RenderOptions& options) {
    if (!making_.shown || options.only || rendering_ % 30) return;
    const GpuScene::Near boxes = scene_->near_boxes(*making_.shown);
    while (near_cursor_ < near_candidates_.size() && Clock::now() < making_.until) {
        const Id id = near_candidates_[near_cursor_++];
        const WorldPlacement* at = w_.alive(id) ? scene_->drawn_at(id) : nullptr;
        if (!at || !scene_->draws(id, options.methods) || in_view(view, *at, w_.has<Bounds>(id))) continue;
        const bool bounded = w_.has<Bounds>(id);
        const Box2 bounds{{at->bmin.x, at->bmin.y}, {at->bmax.x, at->bmax.y}};
        if (bounded && !boxes.goes.overlaps(bounds)) continue;
        if (const auto shown = shown_.find(id.v); shown != shown_.end()) touch_look(shown->second);
        if (const auto old = warmed_.find(id.v); old != warmed_.end()) {
            old->second.used = rendering_;
            touch_look(old->second.look);
        }
        if (bounded && !boxes.comes.overlaps(bounds)) continue;
        const RenderDescription* own = w_.get<RenderDescription>(id);
        const Hash128 look = own ? own->description : library_look(id);
        if (!look) continue;
        const Payloads::For for_entity(w_.payloads(), id);
        Prepared p;
        p.id = p.asks = id;
        p.hash = look;
        std::string error;
        to_come_ = loading_ = false;
        p.d = description(look, error);
        if (!p.d || p.d->scope != Scope::Element) continue;
        Warmed& warm = warmed_[id.v];
        warm.used = rendering_;
        warm.look.description = look;
        const auto photo_file = [&](const Resource& r) {
            return scene_->uses_distances() && is_world(r, Source::Payload) && r.world.type == Reflect<image::Image>::name && r.world.field == "encoded";
        };
        for (const Resource& r : p.d->resources) {
            if (photo_file(r)) continue;
            Hash128 h;
            if (is_world(r, Source::Payload) && payload_of(id, r, h, error)) {
                warm.look.payloads[r.name] = h;
                w_.payloads().fetch(h, w_.step_number());
            }
        }
        if (!find_shaders(p, error)) continue;
        resource_usage(p);
        for (size_t i = 0; i < p.d->resources.size(); ++i)
            if (!photo_file(p.d->resources[i])) payload_here(id, p.d->resources[i], p.usage[i], false, false, error);
        make_pipelines(p, error);
        warm.look.pipelines = std::move(p.compiled);
    }
}

// Once for each description, whichever machine is first.
void Renderer::tell_failure(Id id, const std::string& why) {
    const RenderDescription* own = w_.get<RenderDescription>(id);
    RenderFailure failure{own ? own->description.lo : 0, {}};
    if (const RenderFailure* told = w_.get<RenderFailure>(id); told && told->description == failure.description) return;
    const std::string said = own ? why : cant_be_drawn(why);
    std::strncpy(failure.why, said.c_str(), sizeof(failure.why) - 1);
    w_.set(id, failure);
}

// With nothing to draw yet, the scene's shaders are compiled for when there is.
void Renderer::compile_scene() {
    Prepared p;
    std::string error;
    p.d = description(scene_description_, error);
    if (p.d && find_shaders(p, error)) make_pipelines(p, error);
}

bool Renderer::prepare_scene(Hash128 with, Id alone, Prepared& p, uint32_t width, uint32_t height, std::vector<Refusal>& refused, std::string& error) {
    p.asks = alone;
    p.hash = with;
    p.d = description(p.hash, error);
    if (!p.d) return false;
    if (p.d->scope != Scope::Instances) {
        error = "the scene's description is not an instances description";
        return false;
    }
    if (!sync_scene(error)) return false;
    p.instances = uint32_t(scene_->order().size());
    p.segments = uint32_t(segments_.size());
    if (!prepare_described(p, width, height, error)) return false;
    bind_segment_payloads(p, refused);
    return true;
}

// One command as the device runs it; a per-segment draw reads segment `segment`'s counts and binds its own payloads.
Call Renderer::call_of(const Prepared& p, const Command& c, uint32_t width, uint32_t height, uint32_t segment) const {
    const Shader& s = *p.shaders[c.pipeline];
    size_t n = p.d->resources.size();
    Call call;
    call.action = c.action;
    call.pipeline = p.pipelines[c.pipeline];
    for (const Bind& b : c.binds) {
        bool own = c.per_segment && !p.segment_bound.empty() && is_world(p.d->resources[b.resource], Source::Payload);
        const Bound& r = own ? p.segment_bound[segment * n + b.resource] : p.bound[b.resource];
        call.bindings.push_back({find_param(s, b.param), r.staged ? upload_buffer_ : r.handle, r.offset, r.size});
        call.uses.push_back({call.bindings.back().resource, access_of(call.bindings.back().param->kind)});
    }
    for (int i = 0; i < 3; ++i) call.counts[i] = resolve(c.count[i], {width, height, p.instances, p.segments});
    if (c.indices != kNone) {
        call.indices = p.bound[c.indices].handle;
        call.uses.push_back({call.indices, Access::Index});
    }
    if (c.indirect != kNone) {
        call.indirect = p.bound[c.indirect].handle;
        call.indirect_offset = c.indirect_offset + (c.per_segment ? segment * indirect_bytes(c.action) : 0);
        call.uses.push_back({call.indirect, Access::Indirect});
    }
    return call;
}

// A compute pass runs once; a render pass runs its commands for each segment in [first, end), one segment for an entity.
void Renderer::record_pass(Together& t, const Prepared& p, const Pass& pass, uint32_t width, uint32_t height, uint32_t first, uint32_t end) {
    const bool computes = pass.kind == PassKind::Compute;
    std::vector<Call> calls;
    std::vector<Use> uses;
    for (uint32_t s = first; s < (computes ? first + 1 : end); ++s)
        for (const Command& c : pass.commands) {
            calls.push_back(call_of(p, c, width, height, s));
            uses.insert(uses.end(), calls.back().uses.begin(), calls.back().uses.end());
        }
    if (t.clashes(uses)) draw(t);
    if (computes) {
        std::move(calls.begin(), calls.end(), std::back_inserter(t.computed));
        return;
    }
    const RenderPassInfo onto = p.onto(pass);
    if (t.begun() && !t.takes(p, onto)) draw(t);
    if (!t.begun()) t.begin(onto);
    if (onto.depth.texture) t.deep.push_back(&p);
    t.use(uses);
    std::move(calls.begin(), calls.end(), std::back_inserter(t.drawn));
}

void Renderer::draw(Together& t) {
    for (const Call& c : t.computed) d_.execute(c);
    if (t.begun()) {
        d_.begin_render_pass(t.info);
        for (const Call& c : t.drawn) d_.execute(c);
        d_.end_render_pass();
    }
    t = {};
}

void Renderer::clear_target(DeviceHandle target, uint32_t width, uint32_t height) {
    RenderPassInfo info;
    info.colors.push_back({target, Load::Clear, {0, 0, 0, 0}});
    info.uses.push_back({target, Access::Color});
    info.width = width;
    info.height = height;
    d_.begin_render_pass(info);
    d_.end_render_pass();
}

// Cull and compact first; then segments draw between elements with their own descriptions, in draw order.
RenderResult Renderer::render(const ViewParams& view, DeviceHandle target, uint32_t width, uint32_t height, const RenderOptions& options) {
    const InStep in_step;
    // Entities drawn alone in one step are one rendering, or each would soon drop what the others are drawn with.
    if (!options.only || w_.step_number() != rendered_at_) ++rendering_;
    rendered_at_ = w_.step_number();
    const Clock::time_point began = Clock::now();
    making_ = {options.shown_at ? began + kPrepareTime : Clock::time_point::max(), {view.camera.x, view.camera.y}, {}};
    view_ = options.only ? std::nullopt : std::optional(view);
    if (view_) {
        const double x = view.screen.x / 2.0 / view.zoom, y = view.screen.y / 2.0 / view.zoom;
        making_.shown = Box2{{view.camera.x - x, view.camera.y - y}, {view.camera.x + x, view.camera.y + y}};
    }
    if (options.shown_at) scene_->show_at(*options.shown_at);
    give_turn();
    bring_payloads(options.shown_at ? began + kPrepareTime / 2 : making_.until);
    // All else has its half of the time too, however long a piece took.
    if (options.shown_at) making_.until = std::max(making_.until, Clock::now() + kPrepareTime / 2);
    RenderResult result;
    target_ = {target, Load::Keep, {}};
    staged_.clear();
    ViewData vd = view_data(view, width, height, d_.clip_y_down());
    TimeData td = time_data(w_);
    uint64_t view_at = upload(std::as_bytes(std::span(&vd, 1)));
    uint64_t time_at = upload(std::as_bytes(std::span(&td, 1)));
    auto bind_frame = [&](Prepared& p) {
        for (uint32_t i = 0; i < p.d->resources.size(); ++i) {
            const Resource& r = p.d->resources[i];
            if (is_world(r, Source::View)) p.bound[i] = {kNoHandle, view_at, sizeof(vd), true};
            if (is_world(r, Source::Time)) p.bound[i] = {kNoHandle, time_at, sizeof(td), true};
        }
    };

    if (making_.shown && !options.only && rendering_ % 30 == 0 && near_cursor_ >= near_candidates_.size()) {
        near_candidates_.clear();
        near_cursor_ = 0;
        collecting_near_ = scene_->near_boxes(*making_.shown);
    }
    const std::vector<Id> visible_now = visible(view, options);
    collecting_near_.reset();
    std::vector<Prepared> ready;
    std::vector<DrawKey> keys;
    std::set<size_t> lent;
    for (Id id : visible_now) {
        const Payloads::For look(w_.payloads(), id);
        Prepared p;
        std::string error;
        to_come_ = loading_ = false;
        const RenderDescription* own = w_.get<RenderDescription>(id);
        const Hash128 library = library_look(id);
        bool prepared = prepare(id, own ? own->description : library, p, width, height, error);
        const bool failed = !prepared && !to_come_;
        result.to_come |= to_come_;
        // A node's picture is newer than what this device drew before, and stays until all of the description is here.
        if (to_come_ && scene_->picture(id)) {
            scene_->set_plain(id, false);
            continue;
        }
        Shown& shown = shown_[id.v];
        // One whose new description isn't all here yet is drawn by the one before; alone only while a payload is missing, as its last picture stays until the code is here.
        if (!prepared && to_come_ && shown.description && shown.description != p.hash) {
            if (options.only && !p.has_code) {
                result.awaits_code = true;
                continue;
            }
            p = {};
            prepared = prepare(id, shown.description, p, width, height, error);
            p.has_bounds = false;
        }
        // Without any it shows its plain look, which for a model is the library's description.
        if (!prepared && own && library) {
            std::string why;
            p = {};
            prepared = prepare(id, library, p, width, height, why);
            result.to_come |= to_come_;
        }
        scene_->set_plain(id, !prepared);
        if (failed) tell_failure(id, error);
        shown.description = prepared ? p.hash : Hash128{};
        shown.pipelines = std::move(p.compiled);
        if (!prepared) {
            result.refused.push_back({id, error, loading_});
            continue;
        }
        bind_frame(p);
        scene_->drop_picture(id);
        DrawKey key = draw_key(p.at, p.id, order_);
        key.screen = scene_->screen_entity(p.id);
        keys.push_back(key);
        ready.push_back(std::move(p));
        // They are drawn one after another, so the next one draws into the same depth texture.
        for (size_t i = 0; i < pool_.size(); ++i)
            if (std::exchange(pool_[i].busy, false)) lent.insert(i);
    }
    for (const size_t i : lent) pool_[i].busy = true;
    Prepared scene;
    bool scene_ready = false;
    segments_.clear();
    if (scene_description_) {
        scene_->update(options.methods, making_);
        if (!options.only) draw_lasso(w_, *scene_, view.zoom);
        scene_->atlas().sweep(rendering_);
        segments_ = options.only ? scene_->segments_of(options.only) : scene_->segments(keys);
        if (segments_.empty()) {
            compile_scene();
        } else {
            std::string error;
            to_come_ = loading_ = false;
            scene_ready = prepare_scene(scene_description_, options.only, scene, width, height, result.refused, error);
            const bool waits = !scene_ready && to_come_, failed = !scene_ready && !to_come_;
            result.to_come |= waits;
            if (failed) result.refused.push_back({Id{}, "the GPU scene: " + error, false});
            // One whose new shaders aren't all here yet, or can't be used, is drawn by those before.
            if (!scene_ready && scene_shown_.description && scene_shown_.description != scene_description_) {
                scene = {};
                scene_ready = prepare_scene(scene_shown_.description, options.only, scene, width, height, result.refused, error);
            }
            if (scene_ready) {
                scene_shown_ = {scene.hash, {}, std::move(scene.compiled)};
                bind_frame(scene);
            } else if (waits) {
                result.refused.push_back({Id{}, "the GPU scene: " + error, loading_});
            }
        }
    }
    if (making_.shown && rendering_ % 30 == 0) scene_->file_view(*making_.shown);
    warm_near(view, options);
    if (!flush_uploads()) {
        result.failed = "the device could not make the upload buffer";
        ready.clear();
        scene_ready = false;
    }
    if (options.clear) clear_target(target, width, height);
    Together together;
    if (scene_ready)
        for (const Pass& pass : scene.d->passes)
            if (pass.kind == PassKind::Compute) record_pass(together, scene, pass, width, height, 0, 1);
    size_t next = 0;
    for (size_t i = 0; i <= ready.size(); ++i) {
        size_t end = next;
        while (scene_ready && end < segments_.size() && (i == ready.size() || drawn_before(segments_[end].first, keys[i]))) ++end;
        if (end > next)
            for (const Pass& pass : scene.d->passes)
                if (pass.kind == PassKind::Render) record_pass(together, scene, pass, width, height, uint32_t(next), uint32_t(end));
        next = end;
        if (i == ready.size()) break;
        for (const Pass& pass : ready[i].d->passes) record_pass(together, ready[i], pass, width, height, 0, 1);
    }
    draw(together);
    bool submitted = d_.submit(&result.failed);
    result.drawn = submitted ? uint32_t(ready.size()) : 0;
    result.scene_items = submitted && scene_ready ? scene_->items_drawn() : 0;

    sweep_pool();
    for (auto* m : {&samplers_, &constants_}) sweep(*m);
    sweep_pipelines();
    sweep_payloads();
    sweep_sources();
    sweep_persistent();
    return result;
}

uint32_t bytes_per_pixel(Format f) {
    switch (f) {
    case Format::RGBA8Unorm: return 4;
    case Format::RGBA16Float: return 8;
    case Format::RGBA32Float: return 16;
    case Format::R8Unorm: return 1;
    case Format::R16Float: return 2;
    case Format::R32Float: return 4;
    case Format::RG16Float: return 4;
    case Format::RG32Float: return 8;
    case Format::R32Uint: return 4;
    case Format::Depth32Float: return 4;
    case Format::RGBA8Srgb: return 4;
    }
    return 0;
}

} // namespace dv::render
