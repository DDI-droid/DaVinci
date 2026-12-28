#pragma once
#include <functional>
#include <memory>
#include <string>

#include "agent/program.hpp"
#include "agent/shared_world.hpp"
#include "davinci/copy.hpp"

// An asynchronous system that an agent wrote runs in a process of its own, where the board's memory is read-only.
namespace dv::code_process {

// Runs `what` in `program`, a process that is ended with this one. It finds the board's memory where `world` has it, and the session's code in `code_file`, if there is one, as kCodeFd; that is closed here.
std::unique_ptr<AsyncRun> run_in_own_process(const SharedWorld& world, const std::string& program, const std::string& what, const CopyStart& copy, int code_file = -1);

// What such a program does: finds its function once the board is mapped, runs it on a copy, and ends.
[[noreturn]] void run_async_process(const ProgramArgs& args, const std::function<World::SystemFn(const std::string& what)>& find);

} // namespace dv::code_process
