#pragma once
#include <vector>

#include "compiler/code.hpp"

// The shaders that agents' code brought, compiled, for dv::code_process::shader() to find by their Slang.
namespace dv::code_process {

// Kept for the life of the process, as the code that asks for them is.
void keep_shaders(std::vector<compiler::Shader> shaders);

} // namespace dv::code_process
