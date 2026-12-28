#pragma once
#include <string>

#include "agent/shared_world.hpp"
#include "davinci/copy.hpp"
#include "davinci/process/fd.hpp"

namespace dv::python {

// A process of a program as an asynchronous system of the board: it asked for its copy over this connection, which closes when it ends.
void add_program(World& w, const std::string& name, const Author& author, const code_process::SharedWorld& shared, process::Fd connection);

} // namespace dv::python
