#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/render/shader.hpp"

// Compiles Slang on the node: library shaders at build time, agent shaders at runtime.
namespace dv::render {

struct Compiled {
    Shader shader;
    std::vector<std::byte> spirv;
};

class SlangCompiler {
public:
    // `search_paths` are where `import` finds modules, such as the library's shaders directory.
    explicit SlangCompiler(std::vector<std::string> search_paths);
    ~SlangCompiler();
    SlangCompiler(const SlangCompiler&) = delete;
    SlangCompiler& operator=(const SlangCompiler&) = delete;

    // Compiles every entry point the source defines into one SPIR-V module and reflects its parameters.
    // On failure returns nothing and the compiler's diagnostics.
    std::optional<Compiled> compile(const std::string& name, const std::string& source, std::string* error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Stores the compiled code as a payload and the shader record that names it; returns the record's hash.
Hash128 store(World& w, Compiled& c);

} // namespace dv::render
