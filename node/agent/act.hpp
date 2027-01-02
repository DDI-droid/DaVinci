#pragma once

#include <string>
#include <string_view>

#include "agent/forms.hpp"
#include "davinci/world.hpp"

namespace dv::agents {

bool set_field(World& w, Id id, std::string_view field, std::string_view value, std::string& why);
bool apply_act(World& w, const work::Act& action, std::string& description);

} // namespace dv::agents
