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

// Where a parameter is bound: a Vulkan descriptor set and binding, and a Metal argument table index for its kind.
struct Param {
    std::string name;
    ParamKind kind = ParamKind::Uniform;
    uint32_t vulkan_set = 0;
    uint32_t vulkan_binding = 0;
    uint32_t metal_index = 0;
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
// What a description writes: only its own resources, and in a render pass by one command.
std::string check_access(const Description& d, std::span<const Shader* const> shaders);

std::vector<std::byte> encode(const Shader& s);
std::optional<Shader> decode_shader(std::span<const std::byte> bytes, std::string* error = nullptr);

Hash128 put(World& w, const Shader& s);
std::optional<Shader> get_shader(World& w, Hash128 h, std::string* error = nullptr);

} // namespace dv::render
