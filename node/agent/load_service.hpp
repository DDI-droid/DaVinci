#pragma once
#include <string>

#include "agent/code_process_runtime.hpp"

namespace dv::code_process {

// The load thread: loads the session's compiled code, says Ready, starts each snippet sent; ends the process when the socket closes.
[[noreturn]] void serve_loads(CodeProcessRuntime& rt);

// The code of one asynchronous system, by its behavior, for the process that runs it; the session's code loads first.
World::SystemFn load_system(const std::string& behavior);

} // namespace dv::code_process
