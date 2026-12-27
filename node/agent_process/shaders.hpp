#pragma once
#include <functional>
#include <string>
#include <vector>

#include "compiler/compiler.hpp"

namespace dv::agent_process {

// Compiles agents' shaders for the iPad's Metal and the node's Vulkan; their imports are found in these directories.
std::function<std::string(const compiler::ShaderSource&, compiler::Shader&)> shader_compiler(std::vector<std::string> search_paths);

} // namespace dv::agent_process
