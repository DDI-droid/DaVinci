#pragma once
#include <vector>

#include "compiler/code.hpp"

// The layouts Clang gave agent code's structs, so World::type<T>() finds them without DV_FIELDS.
namespace dv::code_process {

// Keeps a compiled snippet's records for the life of the process; a redefinition is another C++ name, kept beside.
void keep_records(const std::vector<compiler::Record>& records);

// Installs the lookup in the core, before agent code runs.
void use_compiled_layouts();

} // namespace dv::code_process
