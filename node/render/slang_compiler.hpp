#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/render/shader.hpp"

// Compiles Slang on the node, for library shaders at build time and agent shaders at runtime: Slang makes SPIR-V,
// which the SPIR-V validator checks, and SPIRV-Cross makes each entry point's Metal source from that SPIR-V.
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

    // Compiles every entry point the source defines into one SPIR-V module and Metal source per entry point, and
    // reflects the parameters. On failure returns nothing and the compiler's diagnostics.
    std::optional<Compiled> compile(const std::string& name, const std::string& source, std::string* error);

    // The pinned compiler versions, which every shader record carries.
    std::string versions() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Stores the SPIR-V and each entry point's Metal source as payloads, and the shader record that names them.
Hash128 store(World& w, Compiled& c);

} // namespace dv::render
