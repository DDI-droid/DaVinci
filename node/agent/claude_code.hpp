#pragma once

#include <memory>
#include <string>

#include "agent/model.hpp"

namespace dv::agents {

// The unmodified Claude Code which the user signed in on this machine, run in the board's folder. DaVinci's loop runs every tool it asks for.
std::unique_ptr<Model> claude_code_model(ModelSettings settings, std::string folder);

} // namespace dv::agents
