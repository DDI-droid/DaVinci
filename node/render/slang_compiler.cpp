#include "slang_compiler.hpp"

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

// Buffer contents must lay out the same in SPIR-V and Metal: no three-wide vectors or matrices, which Metal pads
// differently, and no pointers. Returns the first offending member, or empty.
std::string check_layout(slang::TypeLayoutReflection* t, const std::string& path, int depth = 0) {
    if (!t || depth > kMaxLayoutDepth) return {};
    switch (t->getKind()) {
    case slang::TypeReflection::Kind::Vector:
        return t->getElementCount() == 3 ? path + " is a three-wide vector; use four" : std::string();
    case slang::TypeReflection::Kind::Matrix:
        return t->getRowCount() == 3 || t->getColumnCount() == 3 ? path + " is a matrix three wide; use four" : std::string();
    case slang::TypeReflection::Kind::Pointer: return path + " is a pointer";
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
void assign_metal_indices(Shader& s) {
    uint32_t buffers = 0, textures = 0, samplers = 0;
    for (Param& p : s.params) {
        if (buffer_kind(p.kind)) p.metal_index = buffers++;
        else if (p.kind == ParamKind::Sampler) p.metal_index = samplers++;
        else p.metal_index = textures++;
    }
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
        s.params.push_back({v->getName(), *kind, v->getBindingSpace(), v->getBindingIndex(), 0});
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
    assign_metal_indices(s);
    return true;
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

    slang::CompilerOptionEntry options[] = {
        {slang::CompilerOptionName::VulkanUseEntryPointName, {slang::CompilerOptionValueKind::Int, 1, 0, nullptr, nullptr}},
        {slang::CompilerOptionName::ValidateWithDownstreamCompiler, {slang::CompilerOptionValueKind::Int, 1, 0, nullptr, nullptr}},
    };
    slang::TargetDesc target{};
    target.format = SLANG_SPIRV;
    target.profile = impl_->global->findProfile(kSpirvProfile);
    target.flags = SLANG_TARGET_FLAG_GENERATE_WHOLE_PROGRAM;
    target.compilerOptionEntries = options;
    target.compilerOptionEntryCount = uint32_t(std::size(options));
    std::vector<const char*> paths;
    for (const std::string& p : impl_->search_paths) paths.push_back(p.c_str());
    slang::SessionDesc desc{};
    desc.targets = &target;
    desc.targetCount = 1;
    desc.searchPaths = paths.data();
    desc.searchPathCount = SlangInt(paths.size());
    Slang::ComPtr<slang::ISession> session;
    if (SLANG_FAILED(impl_->global->createSession(desc, session.writeRef()))) return fail("creating a Slang session failed");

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
    if (!reflect(linked->getLayout(0), out.shader, error)) return std::nullopt;
    const auto* bytes = static_cast<const std::byte*>(code->getBufferPointer());
    out.spirv.assign(bytes, bytes + code->getBufferSize());
    std::vector<uint32_t> words(out.spirv.size() / sizeof(uint32_t));
    std::memcpy(words.data(), out.spirv.data(), words.size() * sizeof(uint32_t));
    for (const EntryPoint& e : out.shader.entries) {
        out.msl.emplace_back();
        if (!to_msl(words, out.shader, e, out.msl.back(), error)) return std::nullopt;
    }
    out.shader.compilers = versions();
    return out;
}

Hash128 store(World& w, Compiled& c) {
    c.shader.spirv = w.payloads().put(c.spirv.data(), c.spirv.size(), w.step_number());
    for (size_t i = 0; i < c.shader.entries.size() && i < c.msl.size(); ++i)
        c.shader.entries[i].msl = w.payloads().put(c.msl[i].data(), c.msl[i].size(), w.step_number());
    return put(w, c.shader);
}

} // namespace dv::render
