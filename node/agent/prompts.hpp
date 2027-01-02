#pragma once

#include <string_view>

// What each kind of agent is told. Tested word for word; change them only with the tests of the whole conversation.
namespace dv::agents::prompts {

extern const std::string_view interaction, companion, yes;
// The main agent and its subagents; the main agent gets main_too after it.
extern const std::string_view worker, main_too;

} // namespace dv::agents::prompts
