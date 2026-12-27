#pragma once
#include <functional>

#include "agent/code_process_runtime.hpp"

namespace dv::code_process {

// The code process maps the world first, loads agents' compiled code on a thread and answers turns.
[[noreturn]] void run_code_process(int argc, char** argv, const std::function<void(CodeProcessRuntime&)>& install);

} // namespace dv::code_process
