#pragma once
#include <functional>

#include "agent/board_process_runtime.hpp"

namespace dv::agent {

// The board process maps the world first, loads Clang-REPL, compiles on a thread and answers turns.
[[noreturn]] void run_board_process(int argc, char** argv, const std::function<void(BoardProcessRuntime&)>& install);

} // namespace dv::agent
