#pragma once
#include "agent/code_process_runtime.hpp"

namespace dv::code_process {

// The load thread: loads the session's compiled code, says Ready, starts each snippet sent; ends the process when the socket closes.
[[noreturn]] void serve_loads(CodeProcessRuntime& rt);

} // namespace dv::code_process
