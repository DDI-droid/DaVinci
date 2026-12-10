#include "davinci/render/description.hpp"

#include <cmath>
#include <set>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv::render {

namespace {

constexpr uint32_t kMagic = 0x44525644; // "DVRD"
constexpr uint32_t kIndirectAlign = 4;
constexpr float kMaxRelativeExtent = 4;

bool is_depth(Format f) { return f == Format::Depth32Float; }
bool is_float32(Format f) { return f == Format::RGBA32Float || f == Format::R32Float || f == Format::RG32Float; }

bool texture_source(Source s) { return s == Source::Target || s == Source::Payload || s == Source::TextureSource; }
bool buffer_source(Source s) { return s != Source::Target && s != Source::TextureSource; }
bool element_only(Source s) { return s == Source::Element || s == Source::Component || s == Source::TextureSource; }
bool scene_only(Source s) {
    return s == Source::Instances || s == Source::Elements || s == Source::Order || s == Source::Segments || s == Source::Counts || s == Source::Atlas;
}

std::string named(const char* what, const std::string& name, const char* problem) { return std::string(what) + " '" + name + "': " + problem; }

std::string check_world(const Description& d, const Resource& r) {
    const WorldBinding& b = r.world;
    if (r.kind == Kind::Texture && !texture_source(b.source)) return named("resource", r.name, "this source cannot be a texture");
    if (r.kind == Kind::Buffer && !buffer_source(b.source)) return named("resource", r.name, "this source cannot be a buffer");
    if (r.kind == Kind::Sampler) return named("resource", r.name, "a sampler is not bound from the world");
    if (b.source == Source::Target && r.format != kWorkingFormat) return named("resource", r.name, "the target is in the working format");
    if (d.scope == Scope::Instances && element_only(b.source)) return named("resource", r.name, "an element source in an instances description");
    if (d.scope == Scope::Element && scene_only(b.source)) return named("resource", r.name, "instances in an element description");
    if ((b.source == Source::Component || b.source == Source::Payload) && b.type.empty()) return named("resource", r.name, "needs a component type");
    if (b.source == Source::Payload && (b.field.empty() || b.view.empty())) return named("resource", r.name, "a payload needs a field and a view");
    return {};
}

std::string check_resource(const Description& d, const Resource& r) {
    if (r.name.empty() || r.name.size() > kMaxNameBytes) return "a resource name is empty or too long";
    if (r.origin == Origin::World) return check_world(d, r);
    switch (r.kind) {
    case Kind::Sampler:
        if (r.origin != Origin::Constant) return named("sampler", r.name, "samplers are constant");
        return {};
    case Kind::Texture: {
        if (r.origin == Origin::Constant) return named("texture", r.name, "a constant texture is a payload instead");
        const Extent& e = r.extent;
        float limit = e.relative ? kMaxRelativeExtent : float(kMaxTexturePixels);
        if (!(e.width > 0 && e.height > 0 && e.width <= limit && e.height <= limit)) return named("texture", r.name, "size out of range");
        if (!e.relative && (std::floor(e.width) != e.width || std::floor(e.height) != e.height || e.width < 1 || e.height < 1))
            return named("texture", r.name, "a size in pixels is a whole number from 1");
        return {};
    }
    case Kind::Buffer:
        if (r.origin == Origin::Constant) {
            if (r.data.empty() || r.data.size() > kMaxConstantBytes) return named("buffer", r.name, "constant data empty or too large");
            return {};
        }
        if (r.bytes == 0 && r.per_instance == 0 && r.per_segment == 0) return named("buffer", r.name, "has no size");
        if (r.bytes > kMaxBufferBytes || r.per_instance > kMaxConstantBytes || r.per_segment > kMaxConstantBytes) return named("buffer", r.name, "too large");
        if ((r.per_instance || r.per_segment) && d.scope != Scope::Instances)
            return named("buffer", r.name, "sized per instance outside an instances description");
        return {};
    }
    return named("resource", r.name, "unknown kind");
}

std::string check_pipeline(const Pipeline& p) {
    if (!p.shader) return "a pipeline has no shader";
    bool render = !p.vertex.empty() || !p.fragment.empty();
    if (p.is_compute() == render) return "a pipeline is either compute or vertex and fragment";
    if (render && (p.vertex.empty() || p.fragment.empty())) return "a render pipeline needs a vertex and a fragment entry";
    return {};
}

const Resource* resource_at(const Description& d, uint32_t i) { return i < d.resources.size() ? &d.resources[i] : nullptr; }

bool is_target(const Resource& r) { return r.origin == Origin::World && r.world.source == Source::Target; }

std::string check_attachment(const Description& d, const Attachment& a, bool depth) {
    const Resource* r = resource_at(d, a.resource);
    if (!r || r->kind != Kind::Texture) return "an attachment is not a texture";
    if (is_depth(r->format) != depth) return named("attachment", r->name, depth ? "depth needs a depth format" : "colour cannot be a depth format");
    return {};
}

std::string check_count(const Description& d, const Count& c) {
    if ((c.basis == Basis::Instances || c.basis == Basis::Segments) && d.scope != Scope::Instances) return "a count per instance outside an instances description";
    if (c.basis != Basis::Constant && c.value == 0) return "a count divides by zero";
    return {};
}

std::string check_buffer_ref(const Description& d, uint32_t i, const char* what) {
    const Resource* r = resource_at(d, i);
    if (!r || r->kind != Kind::Buffer) return std::string(what) + " is not a buffer";
    return {};
}

std::string check_command(const Description& d, const Pass& p, const Command& c, const std::set<uint32_t>& attached) {
    if (c.pipeline >= d.pipelines.size()) return named("pass", p.name, "a command names no pipeline");
    const Pipeline& pl = d.pipelines[c.pipeline];
    bool dispatch = c.action == Action::Dispatch;
    if (dispatch != (p.kind == PassKind::Compute)) return named("pass", p.name, "dispatches go in compute passes, draws in render passes");
    if (dispatch != pl.is_compute()) return named("pass", p.name, "the command and its pipeline differ in kind");
    if (pl.depth != Depth::Off && p.depth.resource == kNone) return named("pass", p.name, "a depth pipeline needs a depth attachment");
    if (c.binds.size() > kMaxBinds) return named("pass", p.name, "too many bindings");
    for (const Bind& b : c.binds) {
        if (b.param.empty() || b.param.size() > kMaxNameBytes) return named("pass", p.name, "a parameter name is empty or too long");
        const Resource* r = resource_at(d, b.resource);
        if (!r) return named("pass", p.name, "a binding names no resource");
        if (is_target(*r)) return named("pass", p.name, "the target is only drawn into");
        if (attached.count(b.resource)) return named("pass", p.name, "a resource is both attached and bound");
    }
    for (const Count& n : c.count)
        if (std::string e = check_count(d, n); !e.empty()) return e;
    if (c.action == Action::DrawIndexed)
        if (std::string e = check_buffer_ref(d, c.indices, "the index buffer"); !e.empty()) return e;
    if (c.indirect != kNone)
        if (std::string e = check_buffer_ref(d, c.indirect, "the indirect buffer"); !e.empty()) return e;
    if (c.indirect_offset % kIndirectAlign) return named("pass", p.name, "an indirect offset is a multiple of 4");
    if (c.per_segment && (d.scope != Scope::Instances || dispatch)) return named("pass", p.name, "only an instances description's draws run per segment");
    if (d.scope == Scope::Instances && !dispatch && (!c.per_segment || c.indirect == kNone))
        return named("pass", p.name, "an instances description draws once per segment, from indirect counts");
    return {};
}

std::string check_pass(const Description& d, const Pass& p) {
    if (p.name.empty() || p.name.size() > kMaxNameBytes) return "a pass name is empty or too long";
    if (p.commands.size() > kMaxCommands) return named("pass", p.name, "too many commands");
    std::set<uint32_t> attached;
    if (p.kind == PassKind::Compute) {
        if (!p.color.empty() || p.depth.resource != kNone) return named("pass", p.name, "a compute pass has no attachments");
    } else {
        if (p.color.size() > kMaxAttachments) return named("pass", p.name, "too many attachments");
        if (p.color.empty() && p.depth.resource == kNone) return named("pass", p.name, "a render pass needs an attachment");
        for (const Attachment& a : p.color) {
            if (std::string e = check_attachment(d, a, false); !e.empty()) return e;
            attached.insert(a.resource);
        }
        if (p.depth.resource != kNone) {
            if (std::string e = check_attachment(d, p.depth, true); !e.empty()) return e;
            attached.insert(p.depth.resource);
        }
    }
    for (const Command& c : p.commands)
        if (std::string e = check_command(d, p, c, attached); !e.empty()) return e;
    return {};
}

std::string check_names(const std::vector<std::string>& names, const char* what) {
    if (names.size() > kMaxNames) return std::string("too many ") + what;
    for (const std::string& n : names)
        if (n.empty() || n.size() > kMaxNameBytes) return std::string("a name in ") + what + " is empty or too long";
    return {};
}

// Encoding: each list is a count then its items; strings and byte runs are length-prefixed.
void put_str(Writer& w, const std::string& s) { w.str(s); }

void put_names(Writer& w, const std::vector<std::string>& v) {
    w.var(v.size());
    for (const std::string& s : v) put_str(w, s);
}

void put_resource(Writer& w, const Resource& r) {
    put_str(w, r.name);
    w.u8(uint8_t(r.kind));
    w.u8(uint8_t(r.origin));
    w.u8(uint8_t(r.format));
    w.u8(r.extent.relative);
    w.put(r.extent.width);
    w.put(r.extent.height);
    w.u64(r.bytes);
    w.u32(r.per_instance);
    w.u32(r.per_segment);
    w.u8(uint8_t(r.filter));
    w.u8(uint8_t(r.address));
    w.bytes(r.data.data(), r.data.size());
    w.u8(uint8_t(r.world.source));
    put_str(w, r.world.type);
    put_str(w, r.world.field);
    put_str(w, r.world.view);
}

void put_pipeline(Writer& w, const Pipeline& p) {
    w.put(p.shader);
    put_str(w, p.vertex);
    put_str(w, p.fragment);
    put_str(w, p.compute);
    w.u8(uint8_t(p.topology));
    w.u8(uint8_t(p.blend));
    w.u8(uint8_t(p.cull));
    w.u8(uint8_t(p.depth));
}

void put_attachment(Writer& w, const Attachment& a) {
    w.u32(a.resource);
    w.u8(uint8_t(a.load));
    w.put(a.clear);
}

void put_command(Writer& w, const Command& c) {
    w.u8(uint8_t(c.action));
    w.u32(c.pipeline);
    w.var(c.binds.size());
    for (const Bind& b : c.binds) {
        put_str(w, b.param);
        w.u32(b.resource);
    }
    for (const Count& n : c.count) {
        w.u8(uint8_t(n.basis));
        w.u32(n.value);
    }
    w.u32(c.indices);
    w.u32(c.indirect);
    w.u32(c.indirect_offset);
    w.u8(c.per_segment);
}

void put_pass(Writer& w, const Pass& p) {
    put_str(w, p.name);
    w.u8(uint8_t(p.kind));
    w.var(p.color.size());
    for (const Attachment& a : p.color) put_attachment(w, a);
    put_attachment(w, p.depth);
    w.var(p.commands.size());
    for (const Command& c : p.commands) put_command(w, c);
}

// Decoding mirrors encoding; enums out of range and lists over the limits fail.
class Decoder {
public:
    explicit Decoder(std::span<const std::byte> b) : r_(b.data(), b.size()) {}
    bool ok() const { return ok_ && !r_.failed(); }
    bool finished() const { return r_.done(); }

    template <class E> E enumeration(E last) {
        uint8_t v = r_.u8();
        if (v > uint8_t(last)) ok_ = false;
        return ok_ ? E(v) : E{};
    }
    uint32_t count(uint32_t limit) {
        uint64_t n = r_.var();
        if (n > limit) ok_ = false;
        return ok_ ? uint32_t(n) : 0;
    }
    std::string str() {
        auto [p, n] = r_.bytes();
        if (n > kMaxNameBytes) ok_ = false;
        return ok_ && p ? std::string(reinterpret_cast<const char*>(p), n) : std::string{};
    }
    std::vector<std::string> names() {
        std::vector<std::string> v(count(kMaxNames));
        for (std::string& s : v) s = str();
        return v;
    }
    std::vector<std::byte> data() {
        auto [p, n] = r_.bytes();
        if (n > kMaxConstantBytes) ok_ = false;
        return ok_ && p ? std::vector<std::byte>(p, p + n) : std::vector<std::byte>{};
    }
    Reader& raw() { return r_; }

private:
    Reader r_;
    bool ok_ = true;
};

Resource get_resource(Decoder& d) {
    Resource r;
    r.name = d.str();
    r.kind = d.enumeration(Kind::Sampler);
    r.origin = d.enumeration(Origin::World);
    r.format = d.enumeration(Format::Depth32Float);
    r.extent.relative = d.raw().u8() != 0;
    r.extent.width = d.raw().get<float>();
    r.extent.height = d.raw().get<float>();
    r.bytes = d.raw().u64();
    r.per_instance = d.raw().u32();
    r.per_segment = d.raw().u32();
    r.filter = d.enumeration(Filter::Nearest);
    r.address = d.enumeration(Address::Mirror);
    r.data = d.data();
    r.world.source = d.enumeration(Source::Atlas);
    r.world.type = d.str();
    r.world.field = d.str();
    r.world.view = d.str();
    return r;
}

Pipeline get_pipeline(Decoder& d) {
    Pipeline p;
    p.shader = d.raw().get<Hash128>();
    p.vertex = d.str();
    p.fragment = d.str();
    p.compute = d.str();
    p.topology = d.enumeration(Topology::Points);
    p.blend = d.enumeration(Blend::Replace);
    p.cull = d.enumeration(Cull::Front);
    p.depth = d.enumeration(Depth::TestWrite);
    return p;
}

Attachment get_attachment(Decoder& d) {
    Attachment a;
    a.resource = d.raw().u32();
    a.load = d.enumeration(Load::Discard);
    a.clear = d.raw().get<Vec4>();
    return a;
}

Command get_command(Decoder& d) {
    Command c;
    c.action = d.enumeration(Action::Dispatch);
    c.pipeline = d.raw().u32();
    c.binds.resize(d.count(kMaxBinds));
    for (Bind& b : c.binds) {
        b.param = d.str();
        b.resource = d.raw().u32();
    }
    for (Count& n : c.count) {
        n.basis = d.enumeration(Basis::Segments);
        n.value = d.raw().u32();
    }
    c.indices = d.raw().u32();
    c.indirect = d.raw().u32();
    c.indirect_offset = d.raw().u32();
    c.per_segment = d.raw().u8() != 0;
    return c;
}

Pass get_pass(Decoder& d) {
    Pass p;
    p.name = d.str();
    p.kind = d.enumeration(PassKind::Compute);
    p.color.resize(d.count(kMaxAttachments));
    for (Attachment& a : p.color) a = get_attachment(d);
    p.depth = get_attachment(d);
    p.commands.resize(d.count(kMaxCommands));
    for (Command& c : p.commands) {
        if (!d.ok()) break;
        c = get_command(d);
    }
    return p;
}

const char* feature_name(uint32_t bit) {
    switch (bit) {
    case kFeatureCompute: return "compute";
    case kFeatureIndirect: return "indirect";
    case kFeatureDepth: return "depth";
    case kFeatureFloat32Targets: return "float32 targets";
    case kFeaturePersistent: return "persistent resources";
    case kFeatureTextureSource: return "texture source";
    }
    return "unknown";
}

} // namespace

uint32_t find_resource(const Description& d, std::string_view name) {
    for (uint32_t i = 0; i < d.resources.size(); ++i)
        if (d.resources[i].name == name) return i;
    return kNone;
}

std::string validate(const Description& d) {
    if (d.resources.size() > kMaxResources || d.pipelines.size() > kMaxPipelines || d.passes.size() > kMaxPasses) return "too many resources, pipelines or passes";
    if (std::string e = check_names(d.query, "the query"); !e.empty()) return e;
    if (std::string e = check_names(d.instance_data, "the instance data"); !e.empty()) return e;
    if (d.scope == Scope::Instances && d.query.empty()) return "an instances description needs a query";
    if (d.scope == Scope::Element && (!d.query.empty() || !d.instance_data.empty())) return "an element description has no query or instance data";
    std::set<std::string> seen;
    for (const Resource& r : d.resources) {
        if (std::string e = check_resource(d, r); !e.empty()) return e;
        if (!seen.insert(r.name).second) return named("resource", r.name, "named twice");
    }
    for (const Pipeline& p : d.pipelines)
        if (std::string e = check_pipeline(p); !e.empty()) return e;
    for (const Pass& p : d.passes)
        if (std::string e = check_pass(d, p); !e.empty()) return e;
    return {};
}

uint32_t features(const Description& d) {
    uint32_t f = 0;
    for (const Resource& r : d.resources) {
        if (r.origin == Origin::Persistent) f |= kFeaturePersistent;
        if (r.origin == Origin::World && r.world.source == Source::TextureSource) f |= kFeatureTextureSource;
    }
    for (const Pass& p : d.passes) {
        if (p.kind == PassKind::Compute) f |= kFeatureCompute;
        if (p.depth.resource != kNone) f |= kFeatureDepth;
        for (const Attachment& a : p.color)
            if (const Resource* r = resource_at(d, a.resource); r && is_float32(r->format)) f |= kFeatureFloat32Targets;
        for (const Command& c : p.commands)
            if (c.indirect != kNone) f |= kFeatureIndirect;
    }
    return f;
}

std::string missing_features(uint32_t needed, uint32_t supported) {
    std::string out;
    for (uint32_t bit = 1; bit && bit <= kAllFeatures; bit <<= 1) {
        if (!(needed & bit) || (supported & bit)) continue;
        if (!out.empty()) out += ", ";
        out += feature_name(bit);
    }
    return out;
}

std::vector<std::string> payload_views(const Description& d) {
    std::set<std::string> views;
    for (const Resource& r : d.resources)
        if (r.origin == Origin::World && r.world.source == Source::Payload) views.insert(r.world.view);
    return {views.begin(), views.end()};
}

std::vector<std::byte> encode(const Description& d) {
    Writer w;
    w.u32(kMagic);
    w.u32(kDescriptionVersion);
    w.u8(uint8_t(d.scope));
    put_names(w, d.query);
    put_names(w, d.instance_data);
    w.var(d.resources.size());
    for (const Resource& r : d.resources) put_resource(w, r);
    w.var(d.pipelines.size());
    for (const Pipeline& p : d.pipelines) put_pipeline(w, p);
    w.var(d.passes.size());
    for (const Pass& p : d.passes) put_pass(w, p);
    return std::move(w.buf());
}

std::optional<Description> decode(std::span<const std::byte> bytes, std::string* error) {
    auto fail = [&](std::string why) -> std::optional<Description> {
        if (error) *error = std::move(why);
        return std::nullopt;
    };
    Decoder dec(bytes);
    if (dec.raw().u32() != kMagic) return fail("not a render description");
    if (uint32_t v = dec.raw().u32(); v != kDescriptionVersion) return fail("unknown description version " + std::to_string(v));
    Description d;
    d.scope = dec.enumeration(Scope::Instances);
    d.query = dec.names();
    d.instance_data = dec.names();
    d.resources.resize(dec.count(kMaxResources));
    for (Resource& r : d.resources)
        if (dec.ok()) r = get_resource(dec);
    d.pipelines.resize(dec.count(kMaxPipelines));
    for (Pipeline& p : d.pipelines)
        if (dec.ok()) p = get_pipeline(dec);
    d.passes.resize(dec.count(kMaxPasses));
    for (Pass& p : d.passes)
        if (dec.ok()) p = get_pass(dec);
    if (!dec.ok()) return fail("truncated or malformed description");
    if (!dec.finished()) return fail("trailing bytes after the description");
    if (std::string e = validate(d); !e.empty()) return fail(e);
    return d;
}

Hash128 put(World& w, const Description& d) {
    std::vector<std::byte> b = encode(d);
    return w.payloads().put(b.data(), b.size(), w.step_number());
}

std::optional<Description> get(World& w, Hash128 h, std::string* error) {
    const std::vector<std::byte>* b = w.payloads().fetch(h, w.step_number());
    if (!b) {
        if (error) *error = "the description is not here";
        return std::nullopt;
    }
    return decode(*b, error);
}

} // namespace dv::render
