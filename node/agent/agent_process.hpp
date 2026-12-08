#pragma once
#include <functional>

#include "agent/agent_runtime.hpp"

namespace dv::agent {

// The agent process: maps the world first, loads Clang-REPL, compiles on a thread, answers turns `install` handles.
[[noreturn]] void run_agent_process(int argc, char** argv, const std::function<void(AgentRuntime&)>& install);

} // namespace dv::agent
