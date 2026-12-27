#pragma once
#include "agent/code_process_runtime.hpp"
#include "agent/engine.hpp"

namespace dv::code_process {

// The compile thread: loads the session, says Ready, compiles each snippet sent; ends the process when the socket closes.
[[noreturn]] void serve_compiles(CodeProcessRuntime& rt, Engine& engine);

} // namespace dv::code_process
