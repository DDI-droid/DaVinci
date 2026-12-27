#pragma once
#include "davinci/world.hpp"

namespace dv {

// The board's type for a layout that agents' code brings; kNoType if unsound or a new layout for a board type.
TypeId register_agent_type(World& board, const TypeDesc& d);

} // namespace dv
