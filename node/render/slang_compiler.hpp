#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/render/shader.hpp"

// Slang on the node: SPIR-V the validator checks, then each entry point's Metal source from it by SPIRV-Cross.
namespace dv::render {

struct Compiled {
    Shader shader;
    std::vector<std::byte> spirv;
    // Metal source for each of shader.entries, in order.
    std::vector<std::string> msl;
};

class SlangCompiler {
public:
    // `search_paths` are where `import` finds modules, such as the library's shaders directory.
    explicit SlangCompiler(std::vector<std::string> search_paths);
    ~SlangCompiler();
    SlangCompiler(const SlangCompiler&) = delete;
    SlangCompiler& operator=(const SlangCompiler&) = delete;

    // Every entry point the source defines, with the record that says how to bind it; nothing and why on failure.
    std::optional<Compiled> compile(const std::string& name, const std::string& source, std::string* error);

    // The pinned compiler versions, which every shader record carries.
    std::string versions() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// What is stored of it: the SPIR-V, each entry point's Metal source, and last the shader record, which names them.
std::vector<std::vector<std::byte>> payloads_of(Compiled& c);
// Stores those as payloads; the record's hash.
Hash128 store(World& w, Compiled& c);
// Reads a shader that dv-shaderc compiled, from its files' path without their endings; nothing, and why, on failure.
std::optional<Compiled> read_compiled(const std::string& path, std::string* why);

} // namespace dv::render
