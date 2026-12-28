#pragma once
#include "agent/shared_world.hpp"
#include "davinci/copy.hpp"
#include "davinci/process/fd.hpp"

namespace dv::python {

// A process of a program as an asynchronous system of the board: it asked for its copy over this connection, which closes when it ends.
AsyncStart on_connection(const code_process::SharedWorld& world, process::Fd connection);

} // namespace dv::python
