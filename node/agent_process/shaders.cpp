#include "agent_process/shaders.hpp"

#if DV_SHADER_COMPILER
#include "render/slang_compiler.hpp"
#endif

namespace dv::agent_process {

namespace {

std::string place(const compiler::ShaderSource& s) { return "the shader at " + s.file + ":" + std::to_string(s.line) + ": "; }

} // namespace

#if DV_SHADER_COMPILER
std::function<std::string(const compiler::ShaderSource&, compiler::Shader&)> shader_compiler(std::vector<std::string> search_paths) {
    return [search_paths = std::move(search_paths)](const compiler::ShaderSource& source, compiler::Shader& made) -> std::string {
        // Opened by the child that compiles, in 160 ms: kept open at rest it would hold 180 MB for every board.
        static render::SlangCompiler slang(search_paths);
        std::string error;
        // So that Slang names the lines of the snippet.
        const std::string placed = "#line " + std::to_string(source.line) + " \"" + source.file + "\"\n" + source.text;
        std::optional<render::Compiled> compiled = slang.compile(source.file, placed, &error);
        if (!compiled) return place(source) + error + "\n";
        made = {source.text, render::payloads_of(*compiled)};
        return {};
    };
}
#else
std::function<std::string(const compiler::ShaderSource&, compiler::Shader&)> shader_compiler(std::vector<std::string>) {
    return [](const compiler::ShaderSource& source, compiler::Shader&) { return place(source) + "this main node is built without Slang, so it can't compile shaders\n"; };
}
#endif

} // namespace dv::agent_process
