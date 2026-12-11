#pragma once
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/render/description.hpp"

// A shader: written once in Slang, compiled on the node to SPIR-V, and by SPIRV-Cross from that to Metal source.
namespace dv::render {

constexpr uint32_t kShaderVersion = 3;
constexpr uint32_t kMaxEntries = 64;
constexpr uint32_t kMaxParams = 128;
constexpr uint32_t kMaxParamFields = 256;
// Descriptor sets every Vulkan device binds at once, and bindings a set may number.
constexpr uint32_t kMaxSets = 4;
constexpr uint32_t kMaxBindings = kMaxParams;
// Metal's argument tables per stage on every iPad that runs MSL 3.0 (Metal feature set tables, Apple3 family).
constexpr uint32_t kMetalBuffers = 31, kMetalTextures = 31, kMetalSamplers = 16;

enum class Stage : uint8_t { Vertex, Fragment, Compute };

// Uniform: read-only constants. Storage: a read-only buffer. StorageRW: a writable buffer.
enum class ParamKind : uint8_t { Uniform, Storage, StorageRW, Texture, StorageTexture, Sampler };

// An entry point, its Metal source (Metal takes one function per source) and the parameters it uses, by index.
struct EntryPoint {
    std::string name;
    Stage stage = Stage::Vertex;
    uint32_t threads[3] = {1, 1, 1};
    Hash128 msl;
    std::vector<uint32_t> params;
};

// A leaf of a buffer element as the shader lays it out: its path (a.b.x), byte offset, and array stride (0: one value).
struct ParamField {
    std::string name;
    uint32_t offset = 0, stride = 0;
};

// Where a parameter is bound (a Vulkan set and binding, a Metal index in its table) and how its buffer element lies.
struct Param {
    std::string name;
    ParamKind kind = ParamKind::Uniform;
    uint32_t vulkan_set = 0;
    uint32_t vulkan_binding = 0;
    uint32_t metal_index = 0;
    uint32_t element = 0;
    std::vector<ParamField> fields;
};

// Code is in payloads of its own, fetched only by the device that runs it; `compilers` names the versions that made it.
struct Shader {
    std::vector<EntryPoint> entries;
    std::vector<Param> params;
    Hash128 spirv;
    std::string compilers;
};

const EntryPoint* find_entry(const Shader& s, std::string_view name);
const Param* find_param(const Shader& s, std::string_view name);

// The first problem found, or empty.
std::string validate(const Shader& s);
// The first way a description's use of this shader breaks it: a missing entry point, or a parameter missing or unbound.
std::string check_use(const Description& d, uint32_t pipeline, const Shader& s);
// Whether a component's C++ layout puts every value where this buffer parameter reads it; empty when it does.
std::string check_component_layout(const Param& p, const TypeInfo& t);
// What a description writes: only its own resources, and in a render pass by one command.
std::string check_access(const Description& d, std::span<const Shader* const> shaders);

std::vector<std::byte> encode(const Shader& s);
std::optional<Shader> decode_shader(std::span<const std::byte> bytes, std::string* error = nullptr);

Hash128 put(World& w, const Shader& s);
std::optional<Shader> get_shader(World& w, Hash128 h, std::string* error = nullptr);

// A shader file, as dv-shaderc writes it: the record, then each payload it names (SPIR-V, then each entry point's Metal
// source), each after its length as a little-endian uint64.
std::vector<std::byte> encode_shader_file(const Shader& s, std::span<const std::span<const std::byte>> payloads);
// Puts a shader file's payloads and record into w, pinned, since no component names a library shader; the record's
// hash, or nothing when the file is malformed or its payloads are not exactly those its record names.
std::optional<Hash128> put_shader_file(World& w, std::span<const std::byte> file, std::string* error = nullptr);

} // namespace dv::render
