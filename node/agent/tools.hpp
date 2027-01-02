#pragma once

#include "davinci/world.hpp"

#include <string>

namespace dv::agents {

// The history at start is a boundary: calls before it are recovered by the worker loop.
void tools(World& w, Id agent, Id boundary, const std::string& directory);

} // namespace dv::agents
