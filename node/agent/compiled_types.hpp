#pragma once
#include <vector>

#include "agent/engine.hpp"

// The layouts the board's Clang session gave the structs agent code defined, so World::type<T>() of one of them finds
// its layout from the compiler (the core's set_compiled_layouts), with no DV_FIELDS written by hand.
namespace dv::agent {

// Keeps a compiled snippet's records for the life of the process; a redefinition is another C++ name, kept beside.
void keep_records(const std::vector<Record>& records);

// Installs the lookup in the core, before agent code runs.
void use_compiled_layouts();

} // namespace dv::agent
