#pragma once
#include "agent/board_process_runtime.hpp"
#include "agent/engine.hpp"

namespace dv::board_process {

// The compile thread: loads the session, says Ready, compiles each snippet sent; ends the process when the socket closes.
[[noreturn]] void serve_compiles(BoardProcessRuntime& rt, Engine& engine);

} // namespace dv::board_process
