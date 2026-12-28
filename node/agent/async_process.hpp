#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "agent/program.hpp"
#include "agent/shared_world.hpp"
#include "davinci/world.hpp"

// An asynchronous system that an agent wrote runs in a process of its own, and the agents' own all in the agent process; the board's memory is read-only there.
namespace dv::code_process {

// Runs `what` in `program`, a process that is ended with this one. It finds the board's memory where `world` has it, and the session's code in `code_file`, if there is one, as kCodeFd; that is closed here.
std::unique_ptr<AsyncRun> run_in_own_process(const SharedWorld& world, const std::string& program, const std::string& what, const CopyStart& copy, int code_file = -1);

// What such a program does: finds its function once the board is mapped, runs it on a copy, and ends.
[[noreturn]] void run_async_process(const ProgramArgs& args, const std::function<World::SystemFn(const std::string& what)>& find);

// The board process's side of the copies in the agent process, one for each of the agents' own systems.
class AgentCopies {
public:
    explicit AgentCopies(const SharedWorld& world);
    // What every agent process starts with, before its socket: the board's memory, for reading only, and the memory of all copies.
    std::array<int, 2> files() const;
    // Prepares a copy at a free place in that memory, where `ask` has the agent process run its system.
    std::unique_ptr<AsyncRun> run(const CopyStart& copy, const std::function<void(uint32_t place)>& ask);
    // The agent process ended, so what ran there starts again with the next one.
    void ended();

private:
    struct Memory;
    class Run;
    // A run can outlast this until the board's next step.
    std::shared_ptr<Memory> memory_;
    std::shared_ptr<bool> process_runs_;
};

// In the agent process: maps the board, where every copy there finds it.
void map_board(const WorldPlace& place);
// In the agent process: runs a system on the copy at this place, on the caller's thread.
void run_agent_copy(uint32_t place, const std::function<World::SystemFn()>& find);

} // namespace dv::code_process
