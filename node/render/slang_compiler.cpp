#include "slang_compiler.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>

#include <slang-com-ptr.h>
#include <slang.h>
#include <spirv_msl.hpp>

#include "davinci/payloads.hpp"

namespace dv::render {

namespace {

constexpr const char* kSpirvProfile = "spirv_1_5";
// The Metal Shading Language version the iPad compiles: MSL 3.0 runs on iPadOS 16 and later.
constexpr uint32_t kMslMajor = 3, kMslMinor = 0;
constexpr int kMaxLayoutDepth = 16;

std::string text(slang::IBlob* blob) { return blob ? std::string(static_cast<const char*>(blob->getBufferPointer()), blob->getBufferSize()) : std::string(); }

std::optional<Stage> stage_of(SlangStage s) {
    switch (s) {
    case SLANG_STAGE_VERTEX: return Stage::Vertex;
    case SLANG_STAGE_FRAGMENT: return Stage::Fragment;
    case SLANG_STAGE_COMPUTE: return Stage::Compute;
    default: return std::nullopt;
    }
}

spv::ExecutionModel model_of(Stage s) {
    return s == Stage::Vertex ? spv::ExecutionModelVertex : s == Stage::Fragment ? spv::ExecutionModelFragment : spv::ExecutionModelGLCompute;
}

// Only parameter types both backends bind the same way: constant buffers, structured buffers, 2D textures, samplers.
std::optional<ParamKind> kind_of(slang::TypeLayoutReflection* t) {
    switch (t->getKind()) {
    case slang::TypeReflection::Kind::ConstantBuffer: return ParamKind::Uniform;
    case slang::TypeReflection::Kind::SamplerState: return ParamKind::Sampler;
    case slang::TypeReflection::Kind::Resource: break;
    default: return std::nullopt;
    }
    SlangResourceShape shape = SlangResourceShape(t->getResourceShape() & SLANG_RESOURCE_BASE_SHAPE_MASK);
    bool writes = t->getResourceAccess() == SLANG_RESOURCE_ACCESS_READ_WRITE;
    if (shape == SLANG_STRUCTURED_BUFFER || shape == SLANG_BYTE_ADDRESS_BUFFER) return writes ? ParamKind::StorageRW : ParamKind::Storage;
    if (shape == SLANG_TEXTURE_2D) return writes ? ParamKind::StorageTexture : ParamKind::Texture;
    return std::nullopt;
}

bool buffer_kind(ParamKind k) { return k == ParamKind::Uniform || k == ParamKind::Storage || k == ParamKind::StorageRW; }

// What Metal lays out like SPIR-V: no three-wide vectors or matrices, pointers, or resources inside buffer contents.
std::string check_layout(slang::TypeLayoutReflection* t, const std::string& path, int depth = 0) {
    if (!t) return {};
    if (depth > kMaxLayoutDepth) return path + " is nested more than " + std::to_string(kMaxLayoutDepth) + " deep";
    switch (t->getKind()) {
    case slang::TypeReflection::Kind::Vector:
        return t->getElementCount() == 3 ? path + " is a three-wide vector; use four" : std::string();
    case slang::TypeReflection::Kind::Matrix:
        return t->getRowCount() == 3 || t->getColumnCount() == 3 ? path + " is a matrix three wide; use four" : std::string();
    case slang::TypeReflection::Kind::Pointer: return path + " is a pointer";
    case slang::TypeReflection::Kind::Resource:
    case slang::TypeReflection::Kind::SamplerState:
    case slang::TypeReflection::Kind::ConstantBuffer:
    case slang::TypeReflection::Kind::ParameterBlock: return path + " is a resource inside a buffer; make it a parameter of its own";
    case slang::TypeReflection::Kind::Array: return check_layout(t->getElementTypeLayout(), path + "[]", depth + 1);
    case slang::TypeReflection::Kind::Struct:
        for (unsigned i = 0; i < t->getFieldCount(); ++i) {
            slang::VariableLayoutReflection* f = t->getFieldByIndex(i);
            if (std::string e = check_layout(f->getTypeLayout(), path + "." + f->getName(), depth + 1); !e.empty()) return e;
        }
        return {};
    default: return {};
    }
}

// Metal binds buffers, textures and samplers in separate tables; each parameter takes the next index in its table.
std::string assign_metal_indices(Shader& s) {
    uint32_t buffers = 0, textures = 0, samplers = 0;
    for (Param& p : s.params) {
        if (buffer_kind(p.kind)) p.metal_index = buffers++;
        else if (p.kind == ParamKind::Sampler) p.metal_index = samplers++;
        else p.metal_index = textures++;
    }
    auto over = [](uint32_t n, uint32_t limit, const char* what) {
        return "the shader binds " + std::to_string(n) + " " + what + "; Metal has " + std::to_string(limit);
    };
    if (buffers > kMetalBuffers) return over(buffers, kMetalBuffers, "buffers");
    if (textures > kMetalTextures) return over(textures, kMetalTextures, "textures");
    if (samplers > kMetalSamplers) return over(samplers, kMetalSamplers, "samplers");
    return {};
}

// Whether the module holds workgroup (groupshared) memory, which SPIRV-Cross declares in every entry point it emits.
bool has_workgroup_memory(const std::vector<uint32_t>& words) {
    constexpr size_t kHeaderWords = 5, kWordCountShift = 16, kOpcodeMask = 0xFFFF, kVariableStorage = 3;
    for (size_t i = kHeaderWords; i < words.size();) {
        uint32_t count = words[i] >> kWordCountShift, op = words[i] & kOpcodeMask;
        if (count == 0) break;
        if (op == uint32_t(spv::OpVariable) && count > kVariableStorage && i + kVariableStorage < words.size() &&
            words[i + kVariableStorage] == uint32_t(spv::StorageClassWorkgroup))
            return true;
        i += count;
    }
    return false;
}

// Resources SPIRV-Cross adds behind the record's back, which the iPad would never bind.
std::string implicit_resource(const spirv_cross::CompilerMSL& msl) {
    if (msl.needs_buffer_size_buffer()) return "buffer sizes (GetDimensions); pass sizes as data";
    if (msl.needs_swizzle_buffer()) return "texture swizzles";
    if (msl.needs_view_mask_buffer()) return "a view mask";
    if (msl.needs_depth_clip_state_buffer()) return "a depth clip state";
    if (msl.needs_dispatch_base_buffer()) return "a dispatch base";
    if (msl.needs_output_buffer() || msl.needs_patch_output_buffer()) return "an output buffer";
    if (msl.needs_input_threadgroup_mem()) return "input threadgroup memory";
    return {};
}

// The leaves of a buffer element, at byte offsets in the layout the parameter's kind gives (std140 or std430).
void flatten(slang::TypeLayoutReflection* t, const std::string& path, uint32_t base, std::vector<ParamField>& out, int depth = 0) {
    static const char* lanes[4] = {"x", "y", "z", "w"};
    auto join = [&](const std::string& name) { return path.empty() ? name : path + "." + name; };
    switch (t->getKind()) {
    case slang::TypeReflection::Kind::Struct:
        if (depth > kMaxLayoutDepth) return;
        for (unsigned i = 0; i < t->getFieldCount(); ++i) {
            slang::VariableLayoutReflection* f = t->getFieldByIndex(i);
            flatten(f->getTypeLayout(), join(f->getName()), base + uint32_t(f->getOffset(SLANG_PARAMETER_CATEGORY_UNIFORM)), out, depth + 1);
        }
        return;
    case slang::TypeReflection::Kind::Vector: {
        uint32_t lane = uint32_t(t->getElementTypeLayout()->getSize(SLANG_PARAMETER_CATEGORY_UNIFORM));
        for (unsigned i = 0; i < t->getElementCount() && i < 4; ++i) out.push_back({join(lanes[i]), base + i * lane, 0});
        return;
    }
    case slang::TypeReflection::Kind::Array: out.push_back({path, base, uint32_t(t->getElementStride(SLANG_PARAMETER_CATEGORY_UNIFORM))}); return;
    default: out.push_back({path, base, 0}); return;
    }
}

// A buffer parameter's element: its size, and its leaves when it is a struct, which a component's layout must match.
void describe_element(slang::TypeLayoutReflection* element, Param& p) {
    p.element = uint32_t(element->getSize(SLANG_PARAMETER_CATEGORY_UNIFORM));
    if (element->getKind() == slang::TypeReflection::Kind::Struct) flatten(element, "", 0, p.fields);
}

bool reflect(slang::ProgramLayout* layout, Shader& s, std::string* error) {
    auto fail = [&](std::string why) {
        if (error) *error = std::move(why);
        return false;
    };
    for (unsigned i = 0; i < layout->getParameterCount(); ++i) {
        slang::VariableLayoutReflection* v = layout->getParameterByIndex(i);
        std::optional<ParamKind> kind = kind_of(v->getTypeLayout());
        if (!kind) return fail(std::string("parameter '") + v->getName() + "': use ConstantBuffer, a structured buffer, Texture2D or SamplerState");
        if (buffer_kind(*kind))
            if (std::string e = check_layout(v->getTypeLayout()->getElementTypeLayout(), v->getName()); !e.empty()) return fail("parameter " + e);
        s.params.push_back({v->getName(), *kind, v->getBindingSpace(), v->getBindingIndex(), 0, 0, {}});
        if (buffer_kind(*kind)) describe_element(v->getTypeLayout()->getElementTypeLayout(), s.params.back());
    }
    for (SlangUInt i = 0; i < layout->getEntryPointCount(); ++i) {
        slang::EntryPointReflection* e = layout->getEntryPointByIndex(i);
        std::optional<Stage> stage = stage_of(e->getStage());
        if (!stage) return fail(std::string("entry point '") + e->getName() + "': only vertex, fragment and compute run on both devices");
        EntryPoint ep{e->getName(), *stage, {1, 1, 1}, {}};
        if (*stage == Stage::Compute) {
            SlangUInt sizes[3] = {1, 1, 1};
            e->getComputeThreadGroupSize(3, sizes);
            for (int k = 0; k < 3; ++k) ep.threads[k] = uint32_t(sizes[k]);
        }
        s.entries.push_back(ep);
    }
    if (std::string e = assign_metal_indices(s); !e.empty()) return fail(e);
    return true;
}

// Which parameters each entry point uses, from Slang's metadata, so a description must bind them.
bool mark_used(slang::IComponentType* linked, Shader& s, std::string* error) {
    for (size_t e = 0; e < s.entries.size(); ++e) {
        Slang::ComPtr<slang::IMetadata> metadata;
        Slang::ComPtr<slang::IBlob> diagnostics;
        if (SLANG_FAILED(linked->getEntryPointMetadata(SlangInt(e), 0, metadata.writeRef(), diagnostics.writeRef()))) {
            if (error) *error = "Slang gave no metadata for '" + s.entries[e].name + "': " + text(diagnostics);
            return false;
        }
        for (uint32_t p = 0; p < s.params.size(); ++p) {
            bool used = false;
            metadata->isParameterLocationUsed(SLANG_PARAMETER_CATEGORY_DESCRIPTOR_TABLE_SLOT, s.params[p].vulkan_set, s.params[p].vulkan_binding, used);
            if (used) s.entries[e].params.push_back(p);
        }
    }
    return true;
}

Slang::ComPtr<slang::ISession> make_session(slang::IGlobalSession* global, const std::vector<std::string>& search_paths) {
    slang::CompilerOptionEntry options[] = {
        {slang::CompilerOptionName::VulkanUseEntryPointName, {slang::CompilerOptionValueKind::Int, 1, 0, nullptr, nullptr}},
        {slang::CompilerOptionName::ValidateWithDownstreamCompiler, {slang::CompilerOptionValueKind::Int, 1, 0, nullptr, nullptr}},
    };
    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = global->findProfile(kSpirvProfile);
    target.flags = SLANG_TARGET_FLAG_GENERATE_WHOLE_PROGRAM;
    target.compilerOptionEntries = options;
    target.compilerOptionEntryCount = uint32_t(std::size(options));
    std::vector<const char*> paths;
    for (const std::string& p : search_paths) paths.push_back(p.c_str());
    slang::SessionDesc desc{};
    desc.targets = &target;
    desc.targetCount = 1;
    desc.searchPaths = paths.data();
    desc.searchPathCount = SlangInt(paths.size());
    Slang::ComPtr<slang::ISession> session;
    global->createSession(desc, session.writeRef());
    return session;
}

// One entry point's Metal source from the SPIR-V, with every parameter at the Metal index the record gives it.
bool to_msl(const std::vector<uint32_t>& words, const Shader& s, const EntryPoint& e, std::string& out, std::string* error) {
    try {
        spirv_cross::CompilerMSL msl(words);
        spv::ExecutionModel model = model_of(e.stage);
        msl.set_entry_point(e.name, model);
        spirv_cross::CompilerMSL::Options options = msl.get_msl_options();
        options.platform = spirv_cross::CompilerMSL::Options::iOS;
        options.set_msl_version(kMslMajor, kMslMinor);
        // Every iPad that runs MSL 3.0 has an A9 or later, which draws with a base vertex and instance.
        options.ios_support_base_vertex_instance = true;
        msl.set_msl_options(options);
        for (const Param& p : s.params) {
            spirv_cross::MSLResourceBinding b;
            b.stage = model;
            b.desc_set = p.vulkan_set;
            b.binding = p.vulkan_binding;
            b.msl_buffer = b.msl_texture = b.msl_sampler = p.metal_index;
            msl.add_msl_resource_binding(b);
        }
        out = msl.compile();
        if (msl.get_cleansed_entry_point_name(e.name, model) != e.name) {
            if (error) *error = "entry point '" + e.name + "' is a reserved name in Metal; rename it";
            return false;
        }
        if (std::string what = implicit_resource(msl); !what.empty()) {
            if (error) *error = "entry point '" + e.name + "' needs " + what + ", which Metal passes in a resource the shader record does not name";
            return false;
        }
        return true;
    } catch (const std::exception& ex) {
        if (error) *error = "SPIRV-Cross could not make Metal source for '" + e.name + "': " + ex.what();
        return false;
    }
}

} // namespace

struct SlangCompiler::Impl {
    Slang::ComPtr<slang::IGlobalSession> global;
    std::vector<std::string> search_paths;
};

SlangCompiler::SlangCompiler(std::vector<std::string> search_paths) : impl_(std::make_unique<Impl>()) {
    impl_->search_paths = std::move(search_paths);
    slang::createGlobalSession(impl_->global.writeRef());
}

SlangCompiler::~SlangCompiler() = default;

std::string SlangCompiler::versions() const {
    std::string slang = impl_->global ? impl_->global->getBuildTagString() : "none";
    return "slang " + slang + "; spirv-cross " + DV_SPIRV_CROSS_VERSION;
}

std::optional<Compiled> SlangCompiler::compile(const std::string& name, const std::string& source, std::string* error) {
    auto fail = [&](std::string why, slang::IBlob* diagnostics = nullptr) -> std::optional<Compiled> {
        if (error) *error = why + (diagnostics ? ": " + text(diagnostics) : std::string());
        return std::nullopt;
    };
    if (!impl_->global) return fail("the Slang compiler did not start");
    Slang::ComPtr<slang::ISession> session = make_session(impl_->global, impl_->search_paths);
    if (!session) return fail("creating a Slang session failed");

    Slang::ComPtr<slang::IBlob> diagnostics;
    slang::IModule* module = session->loadModuleFromSourceString(name.c_str(), (name + ".slang").c_str(), source.c_str(), diagnostics.writeRef());
    if (!module) return fail("compiling " + name + " failed", diagnostics);
    std::vector<slang::IComponentType*> parts{module};
    std::vector<Slang::ComPtr<slang::IEntryPoint>> entries(size_t(module->getDefinedEntryPointCount()));
    for (SlangInt32 i = 0; i < module->getDefinedEntryPointCount(); ++i) {
        module->getDefinedEntryPoint(i, entries[size_t(i)].writeRef());
        parts.push_back(entries[size_t(i)]);
    }
    if (entries.empty()) return fail(name + " defines no entry points");
    Slang::ComPtr<slang::IComponentType> program, linked;
    if (SLANG_FAILED(session->createCompositeComponentType(parts.data(), SlangInt(parts.size()), program.writeRef(), diagnostics.writeRef())))
        return fail("composing " + name + " failed", diagnostics);
    if (SLANG_FAILED(program->link(linked.writeRef(), diagnostics.writeRef()))) return fail("linking " + name + " failed", diagnostics);
    Slang::ComPtr<slang::IBlob> code;
    if (SLANG_FAILED(linked->getTargetCode(0, code.writeRef(), diagnostics.writeRef())) || !code)
        return fail("generating or validating SPIR-V for " + name + " failed", diagnostics);

    Compiled out;
    if (!reflect(linked->getLayout(0), out.shader, error) || !mark_used(linked, out.shader, error)) return std::nullopt;
    const auto* bytes = static_cast<const std::byte*>(code->getBufferPointer());
    out.spirv.assign(bytes, bytes + code->getBufferSize());
    std::vector<uint32_t> words(out.spirv.size() / sizeof(uint32_t));
    std::memcpy(words.data(), out.spirv.data(), words.size() * sizeof(uint32_t));
    bool draws = std::any_of(out.shader.entries.begin(), out.shader.entries.end(), [](const EntryPoint& e) { return e.stage != Stage::Compute; });
    if (draws && has_workgroup_memory(words))
        return fail(name + " has groupshared memory and draw entry points; Metal refuses it in a draw, so the compute entry points go in a shader of their own");
    for (const EntryPoint& e : out.shader.entries) {
        out.msl.emplace_back();
        if (!to_msl(words, out.shader, e, out.msl.back(), error)) return std::nullopt;
    }
    out.shader.compilers = versions();
    return out;
}

std::vector<std::vector<std::byte>> payloads_of(Compiled& c) {
    std::vector<std::vector<std::byte>> out;
    const auto add = [&](std::span<const std::byte> bytes) {
        out.emplace_back(bytes.begin(), bytes.end());
        return content_hash(bytes.data(), bytes.size());
    };
    c.shader.spirv = add(c.spirv);
    for (size_t i = 0; i < c.shader.entries.size() && i < c.msl.size(); ++i) c.shader.entries[i].msl = add(std::as_bytes(std::span(c.msl[i])));
    add(encode(c.shader));
    return out;
}

Hash128 store(World& w, Compiled& c) {
    Hash128 record;
    for (const std::vector<std::byte>& bytes : payloads_of(c)) record = w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    return record;
}

std::optional<Compiled> read_compiled(const std::string& path, std::string* why) {
    why->clear();
    const auto read = [&](const std::string& ending) {
        std::ifstream file(path + ending, std::ios::binary);
        if (!file) *why = "cannot read " + path + ending;
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    const std::string record = read(".record"), spirv = read(".spv");
    const auto recorded = std::as_bytes(std::span(record));
    std::string undecoded;
    const std::optional<Shader> shader = decode_shader(recorded, &undecoded);
    if (!shader) {
        if (why->empty()) *why = path + ".record: " + undecoded;
        return std::nullopt;
    }
    const auto code = std::as_bytes(std::span(spirv));
    Compiled c{*shader, {code.begin(), code.end()}, {}};
    for (const EntryPoint& entry : shader->entries) c.msl.push_back(read("." + entry.name + ".metal"));
    if (why->empty() && !std::ranges::equal(payloads_of(c).back(), recorded)) *why = path + ": its files are not of one build";
    return why->empty() ? std::optional(std::move(c)) : std::nullopt;
}

} // namespace dv::render
