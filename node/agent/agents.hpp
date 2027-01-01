#pragma once

#include "davinci/world.hpp"

namespace dv::agents {

// The iPad this interaction agent serves, or none for the main board agent.
struct Identity {
    Id ipad;
    char name[64] = {};
};

} // namespace dv::agents

DV_FIELDS(dv::agents::Identity, ipad, name)
DV_SPARSE_LOCAL_SAVED(dv::agents::Identity)
