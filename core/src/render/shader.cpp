#include "davinci/render/shader.hpp"

#include <algorithm>
#include <set>
#include <unordered_set>

#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"

namespace dv::render {

namespace {

constexpr uint32_t kMagic = 0x53525644; // "DVRS"
constexpr uint32_t kMaxCompilersBytes = 256;
constexpr size_t kFileLengthBytes = sizeof(uint64_t);
constexpr unsigned kBitsPerByte = 8;

bool fits(ParamKind p, Kind r) {
    switch (p) {
    case ParamKind::Uniform:
    case ParamKind::Storage:
    case ParamKind::StorageRW: return r == Kind::Buffer;
    case ParamKind::Texture:
    case ParamKind::StorageTexture: return r == Kind::Texture;
    case ParamKind::Sampler: return r == Kind::Sampler;
    }
    return false;
}

std::string check_entry(const Shader& s, const std::string& name, Stage stage) {
    const EntryPoint* e = find_entry(s, name);
    if (!e) return "the shader has no entry point '" + name + "'";
    if (e->stage != stage) return "entry point '" + name + "' is for another stage";
    return {};
}

std::string check_binds(const Description& d, const Command& c, const Shader& s) {
    for (const Bind& b : c.binds) {
        const Param* p = find_param(s, b.param);
        if (!p) return "the shader has no parameter '" + b.param + "'";
        if (!fits(p->kind, d.resources[b.resource].kind)) return "parameter '" + b.param + "' takes another kind of resource";
    }
    return {};
}

// Every parameter an entry point uses is bound, so no shader reads a descriptor nothing wrote.
std::string check_bound(const Command& c, const Shader& s, const std::string& entry) {
    const EntryPoint* e = find_entry(s, entry);
    for (uint32_t i : e->params) {
        const std::string& name = s.params[i].name;
        bool bound = std::any_of(c.binds.begin(), c.binds.end(), [&](const Bind& b) { return b.param == name; });
        if (!bound) return "parameter '" + name + "', which '" + entry + "' uses, is not bound";
    }
    return {};
}

// Metal's three argument tables.
enum class Table : uint32_t { Buffers, Textures, Samplers };

Table table_of(ParamKind k) {
    switch (k) {
    case ParamKind::Uniform:
    case ParamKind::Storage:
    case ParamKind::StorageRW: return Table::Buffers;
    case ParamKind::Texture:
    case ParamKind::StorageTexture: return Table::Textures;
    case ParamKind::Sampler: return Table::Samplers;
    }
    return Table::Buffers;
}

uint32_t table_limit(ParamKind k) {
    switch (table_of(k)) {
    case Table::Buffers: return kMetalBuffers;
    case Table::Textures: return kMetalTextures;
    case Table::Samplers: return kMetalSamplers;
    }
    return 0;
}

// Bindings within what every device has, none shared: a Vulkan set and binding, a Metal index in its table.
std::string check_bindings(const Shader& s) {
    std::set<std::pair<uint32_t, uint32_t>> vulkan, metal;
    for (const Param& p : s.params) {
        if (p.vulkan_set >= kMaxSets || p.vulkan_binding >= kMaxBindings) return "parameter '" + p.name + "' is bound past the Vulkan sets every device has";
        if (p.metal_index >= table_limit(p.kind)) return "parameter '" + p.name + "' is bound past Metal's argument table";
        if (!vulkan.insert({p.vulkan_set, p.vulkan_binding}).second) return "parameter '" + p.name + "' shares a Vulkan binding";
        if (!metal.insert({uint32_t(table_of(p.kind)), p.metal_index}).second) return "parameter '" + p.name + "' shares a Metal index";
    }
    for (const EntryPoint& e : s.entries)
        for (uint32_t i : e.params)
            if (i >= s.params.size()) return "entry point '" + e.name + "' uses a parameter the shader lacks";
    return {};
}

bool writable(ParamKind k) { return k == ParamKind::StorageRW || k == ParamKind::StorageTexture; }

// Only resources made for this element or this description may be written: never shared, constant or world data.
bool own(const Resource& r) { return r.origin == Origin::Transient || r.origin == Origin::Persistent; }

// No barrier can stand between the draws of one render pass, so a resource one of them writes is bound by it alone.
std::string check_pass_writes(const Description& d, const Pass& p, std::span<const Shader* const> shaders) {
    std::vector<uint32_t> writer(d.resources.size(), kNone), binders(d.resources.size(), 0);
    for (uint32_t c = 0; c < p.commands.size(); ++c) {
        const Command& cmd = p.commands[c];
        std::set<uint32_t> bound;
        for (const Bind& b : cmd.binds) {
            const Param* param = find_param(*shaders[cmd.pipeline], b.param);
            if (param && writable(param->kind)) writer[b.resource] = c;
            bound.insert(b.resource);
        }
        if (cmd.indirect != kNone) bound.insert(cmd.indirect);
        if (cmd.indices != kNone) bound.insert(cmd.indices);
        for (uint32_t r : bound) ++binders[r];
    }
    for (uint32_t r = 0; r < d.resources.size(); ++r)
        if (writer[r] != kNone && binders[r] > 1) return "pass '" + p.name + "' writes '" + d.resources[r].name + "' and another of its commands uses it";
    return {};
}

std::string read_str(Reader& r, bool& ok, uint32_t limit = kMaxNameBytes) {
    auto [p, n] = r.bytes();
    if (n > limit) ok = false;
    return ok && p ? std::string(reinterpret_cast<const char*>(p), n) : std::string{};
}

template <class E> E read_enum(Reader& r, E last, bool& ok) {
    uint8_t v = r.u8();
    if (v > uint8_t(last)) ok = false;
    return ok ? E(v) : E{};
}

uint32_t read_count(Reader& r, uint32_t limit, bool& ok) {
    uint64_t n = r.var();
    if (n > limit) ok = false;
    return ok ? uint32_t(n) : 0;
}

} // namespace

const EntryPoint* find_entry(const Shader& s, std::string_view name) {
    for (const EntryPoint& e : s.entries)
        if (e.name == name) return &e;
    return nullptr;
}

const Param* find_param(const Shader& s, std::string_view name) {
    for (const Param& p : s.params)
        if (p.name == name) return &p;
    return nullptr;
}

std::string validate(const Shader& s) {
    if (s.entries.empty() || s.entries.size() > kMaxEntries || s.params.size() > kMaxParams) return "a shader needs entry points, within the limits";
    bool all_msl = std::all_of(s.entries.begin(), s.entries.end(), [](const EntryPoint& e) { return bool(e.msl); });
    if (!s.spirv && !all_msl) return "a shader needs compiled code";
    if (s.compilers.size() > kMaxCompilersBytes) return "the compilers' names are too long";
    std::set<std::string> names;
    for (const EntryPoint& e : s.entries) {
        if (e.name.empty() || e.name.size() > kMaxNameBytes || !names.insert(e.name).second) return "entry point names are unique and short";
        if (e.stage == Stage::Compute && (e.threads[0] == 0 || e.threads[1] == 0 || e.threads[2] == 0)) return "a compute entry point needs a group size";
    }
    names.clear();
    for (const Param& p : s.params)
        if (p.name.empty() || p.name.size() > kMaxNameBytes || !names.insert(p.name).second) return "parameter names are unique and short";
    return check_bindings(s);
}

std::string check_use(const Description& d, uint32_t pipeline, const Shader& s) {
    const Pipeline& pl = d.pipelines[pipeline];
    if (pl.is_compute()) {
        if (std::string e = check_entry(s, pl.compute, Stage::Compute); !e.empty()) return e;
    } else {
        if (std::string e = check_entry(s, pl.vertex, Stage::Vertex); !e.empty()) return e;
        if (std::string e = check_entry(s, pl.fragment, Stage::Fragment); !e.empty()) return e;
    }
    for (const Pass& p : d.passes)
        for (const Command& c : p.commands) {
            if (c.pipeline != pipeline) continue;
            if (std::string e = check_binds(d, c, s); !e.empty()) return e;
            for (const std::string& entry : {pl.vertex, pl.fragment, pl.compute})
                if (!entry.empty())
                    if (std::string e = check_bound(c, s, entry); !e.empty()) return e;
        }
    return {};
}

std::string check_access(const Description& d, std::span<const Shader* const> shaders) {
    for (const Pass& p : d.passes) {
        for (const Command& c : p.commands)
            for (const Bind& b : c.binds) {
                const Param* param = find_param(*shaders[c.pipeline], b.param);
                if (param && writable(param->kind) && !own(d.resources[b.resource]))
                    return "parameter '" + b.param + "' writes '" + d.resources[b.resource].name + "', which is shared; only transient and persistent resources are written";
            }
        if (p.kind == PassKind::Render)
            if (std::string e = check_pass_writes(d, p, shaders); !e.empty()) return e;
    }
    return {};
}

std::string check_component_layout(const Param& p, const TypeInfo& t) {
    std::string type(t.name.view());
    if (p.fields.empty()) {
        if (p.element && p.element != t.size)
            return "parameter '" + p.name + "' reads " + std::to_string(p.element) + " bytes a value, and " + type + " is " + std::to_string(t.size);
        return {};
    }
    for (const ParamField& f : p.fields) {
        const FieldInfo* c = nullptr;
        for (const FieldInfo& field : t.fields)
            if (field.name.view() == f.name) c = &field;
        if (!c) return "parameter '" + p.name + "' reads '" + f.name + "', which " + type + " lacks";
        if (c->offset != f.offset)
            return "'" + f.name + "' is at byte " + std::to_string(c->offset) + " in " + type + " but " + std::to_string(f.offset) + " in the shader";
        if (f.stride && c->count > 1 && c->size != f.stride)
            return "'" + f.name + "' steps " + std::to_string(c->size) + " bytes in " + type + " but " + std::to_string(f.stride) + " in the shader";
    }
    return {};
}

std::vector<std::byte> encode(const Shader& s) {
    Writer w;
    w.u32(kMagic);
    w.u32(kShaderVersion);
    w.var(s.entries.size());
    for (const EntryPoint& e : s.entries) {
        w.str(e.name);
        w.u8(uint8_t(e.stage));
        for (uint32_t t : e.threads) w.u32(t);
        w.put(e.msl);
        w.var(e.params.size());
        for (uint32_t i : e.params) w.u32(i);
    }
    w.var(s.params.size());
    for (const Param& p : s.params) {
        w.str(p.name);
        w.u8(uint8_t(p.kind));
        w.u32(p.vulkan_set);
        w.u32(p.vulkan_binding);
        w.u32(p.metal_index);
        w.u32(p.element);
        w.var(p.fields.size());
        for (const ParamField& f : p.fields) {
            w.str(f.name);
            w.u32(f.offset);
            w.u32(f.stride);
        }
    }
    w.put(s.spirv);
    w.str(s.compilers);
    return std::move(w.buf());
}

std::optional<Shader> decode_shader(std::span<const std::byte> bytes, std::string* error) {
    auto fail = [&](std::string why) -> std::optional<Shader> {
        if (error) *error = std::move(why);
        return std::nullopt;
    };
    Reader r(bytes.data(), bytes.size());
    if (r.u32() != kMagic) return fail("not a shader");
    if (uint32_t v = r.u32(); v != kShaderVersion) return fail("unknown shader version " + std::to_string(v));
    bool ok = true;
    Shader s;
    s.entries.resize(read_count(r, kMaxEntries, ok));
    for (EntryPoint& e : s.entries) {
        e.name = read_str(r, ok);
        e.stage = read_enum(r, Stage::Compute, ok);
        for (uint32_t& t : e.threads) t = r.u32();
        e.msl = r.get<Hash128>();
        e.params.resize(read_count(r, kMaxParams, ok));
        for (uint32_t& i : e.params) i = r.u32();
    }
    s.params.resize(read_count(r, kMaxParams, ok));
    for (Param& p : s.params) {
        p.name = read_str(r, ok);
        p.kind = read_enum(r, ParamKind::Sampler, ok);
        p.vulkan_set = r.u32();
        p.vulkan_binding = r.u32();
        p.metal_index = r.u32();
        p.element = r.u32();
        p.fields.resize(read_count(r, kMaxParamFields, ok));
        for (ParamField& f : p.fields) {
            f.name = read_str(r, ok);
            f.offset = r.u32();
            f.stride = r.u32();
        }
    }
    s.spirv = r.get<Hash128>();
    s.compilers = read_str(r, ok, kMaxCompilersBytes);
    if (!ok || r.failed()) return fail("truncated or malformed shader");
    if (!r.done()) return fail("trailing bytes after the shader");
    if (std::string e = validate(s); !e.empty()) return fail(e);
    return s;
}

Hash128 put(World& w, const Shader& s) {
    std::vector<std::byte> b = encode(s);
    return w.payloads().put(b.data(), b.size(), w.step_number());
}

std::optional<Shader> get_shader(World& w, Hash128 h, std::string* error) {
    const std::vector<std::byte>* b = w.payloads().fetch(h, w.step_number());
    if (!b) {
        if (error) *error = "the shader is not here";
        return std::nullopt;
    }
    return decode_shader(*b, error);
}

namespace {

void append_blob(std::vector<std::byte>& out, std::span<const std::byte> blob) {
    uint64_t n = blob.size();
    for (size_t i = 0; i < kFileLengthBytes; ++i) out.push_back(std::byte(n >> (kBitsPerByte * i)));
    out.insert(out.end(), blob.begin(), blob.end());
}

// The file's blobs in order, or nothing when a length runs past its end.
std::optional<std::vector<std::span<const std::byte>>> file_blobs(std::span<const std::byte> file) {
    std::vector<std::span<const std::byte>> blobs;
    for (size_t at = 0; at < file.size();) {
        if (file.size() - at < kFileLengthBytes) return std::nullopt;
        uint64_t n = 0;
        for (size_t i = 0; i < kFileLengthBytes; ++i) n |= uint64_t(file[at + i]) << (kBitsPerByte * i);
        at += kFileLengthBytes;
        if (n > file.size() - at) return std::nullopt;
        blobs.push_back(file.subspan(at, size_t(n)));
        at += size_t(n);
    }
    return blobs;
}

using HashSet = std::unordered_set<Hash128, Hash128Hash>;

HashSet named_code(const Shader& s) {
    HashSet named;
    if (s.spirv) named.insert(s.spirv);
    for (const EntryPoint& e : s.entries)
        if (e.msl) named.insert(e.msl);
    return named;
}

} // namespace

std::vector<std::byte> encode_shader_file(const Shader& s, std::span<const std::span<const std::byte>> payloads) {
    std::vector<std::byte> out;
    append_blob(out, encode(s));
    for (std::span<const std::byte> p : payloads) append_blob(out, p);
    return out;
}

std::optional<Hash128> put_shader_file(World& w, std::span<const std::byte> file, std::string* error) {
    auto fail = [&](std::string why) -> std::optional<Hash128> {
        if (error) *error = std::move(why);
        return std::nullopt;
    };
    std::optional<std::vector<std::span<const std::byte>>> blobs = file_blobs(file);
    if (!blobs || blobs->empty()) return fail("the shader file is cut short");
    std::optional<Shader> s = decode_shader((*blobs)[0], error);
    if (!s) return std::nullopt;
    HashSet named = named_code(*s), carried;
    for (size_t i = 1; i < blobs->size(); ++i) carried.insert(content_hash((*blobs)[i].data(), (*blobs)[i].size()));
    if (carried != named) return fail("the shader file's code is not the code its record names");
    Payloads& p = w.payloads();
    for (size_t i = 1; i < blobs->size(); ++i) p.pin(p.put((*blobs)[i].data(), (*blobs)[i].size(), w.step_number()), true);
    Hash128 h = put(w, *s);
    p.pin(h, true);
    return h;
}

} // namespace dv::render
