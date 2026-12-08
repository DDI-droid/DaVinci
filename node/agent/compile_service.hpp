#pragma once
#include "agent/agent_runtime.hpp"
#include "agent/engine.hpp"

namespace dv::agent {

// The compile thread: loads the session, says Ready, compiles each snippet sent; ends the process when the socket closes.
[[noreturn]] void serve_compiles(AgentRuntime& rt, Engine& engine);

} // namespace dv::agent
