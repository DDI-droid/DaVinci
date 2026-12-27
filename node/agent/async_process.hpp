#pragma once
#include <functional>
#include <string>

#include "agent/shared_world.hpp"
#include "davinci/copy.hpp"

// An asynchronous system that an agent wrote runs in a process of its own, where the board's memory is read-only.
namespace dv::code_process {

// Runs `what` in `program`, a process that is ended with this one. The board's memory is where `world` has it.
AsyncStart in_own_process(SharedWorld& world, std::string program, std::string what);

// What such a program does: finds its function once the board is mapped, runs it on a copy, and ends.
[[noreturn]] void run_async_process(int argc, char** argv, const std::function<World::SystemFn(const std::string& what)>& find);

} // namespace dv::code_process
