#include "slang_compiler.hpp"

#include <slang-com-ptr.h>
#include <slang.h>

#include "davinci/payloads.hpp"

namespace dv::render {

namespace {

constexpr const char* kSpirvProfile = "spirv_1_5";

std::string text(slang::IBlob* blob) { return blob ? std::string(static_cast<const char*>(blob->getBufferPointer()), blob->getBufferSize()) : std::string(); }

std::optional<Stage> stage_of(SlangStage s) {
    switch (s) {
    case SLANG_STAGE_VERTEX: return Stage::Vertex;
    case SLANG_STAGE_FRAGMENT: return Stage::Fragment;
    case SLANG_STAGE_COMPUTE: return Stage::Compute;
    default: return std::nullopt;
    }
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
    for (unsigned i = 0; i < layout->getParameterCount(); ++i) {
        slang::VariableLayoutReflection* v = layout->getParameterByIndex(i);
        std::optional<ParamKind> kind = kind_of(v->getTypeLayout());
        if (!kind) {
            if (error) *error = std::string("parameter '") + v->getName() + "': use ConstantBuffer, a structured buffer, Texture2D or SamplerState";
            return false;
        }
        s.params.push_back({v->getName(), *kind, v->getBindingSpace(), v->getBindingIndex(), 0});
    }
    for (SlangUInt i = 0; i < layout->getEntryPointCount(); ++i) {
        slang::EntryPointReflection* e = layout->getEntryPointByIndex(i);
        std::optional<Stage> stage = stage_of(e->getStage());
        if (!stage) {
            if (error) *error = std::string("entry point '") + e->getName() + "': only vertex, fragment and compute run on both devices";
            return false;
        }
        EntryPoint ep{e->getName(), *stage, {1, 1, 1}};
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

std::optional<Compiled> SlangCompiler::compile(const std::string& name, const std::string& source, std::string* error) {
    auto fail = [&](std::string why, slang::IBlob* diagnostics = nullptr) -> std::optional<Compiled> {
        if (error) *error = why + (diagnostics ? ": " + text(diagnostics) : std::string());
        return std::nullopt;
    };
    if (!impl_->global) return fail("the Slang compiler did not start");

    slang::CompilerOptionEntry options[] = {
        {slang::CompilerOptionName::VulkanUseEntryPointName, {slang::CompilerOptionValueKind::Int, 1, 0, nullptr, nullptr}},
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
        return fail("generating SPIR-V for " + name + " failed", diagnostics);

    Compiled out;
    if (!reflect(linked->getLayout(0), out.shader, error)) return std::nullopt;
    const auto* bytes = static_cast<const std::byte*>(code->getBufferPointer());
    out.spirv.assign(bytes, bytes + code->getBufferSize());
    return out;
}

Hash128 store(World& w, Compiled& c) {
    c.shader.spirv = w.payloads().put(c.spirv.data(), c.spirv.size(), w.step_number());
    return put(w, c.shader);
}

} // namespace dv::render
