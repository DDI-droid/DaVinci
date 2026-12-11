#pragma once
#include <functional>
#include <string>
#include <string_view>

#include "davinci/world.hpp"

// What agent code calls from a snippet's top level, compiled into the board's agent process.
namespace dv::agent {

// Runs `action` on the board's world in the agent process's next turn, once: never again when the session reloads.
void once(std::function<void(World&)> action);

// A system: `fn` runs on the board's world every board step, as one turn at its place in the step's order of systems.
// A later snippet registering the same name gives it new code from the next step on. From top-level code only.
void system(std::string name, std::function<void(World&)> fn);

// Adds to what the harness reads back for the snippet or the once-action running now.
void print(std::string_view text);

} // namespace dv::agent
