#pragma once
#include <cstdint>
#include <string>
#include <sys/types.h>

#include "agent/shared_world.hpp"

// What a program the board process starts is told, and what it does before anything else.
namespace dv::code_process {

struct ProgramArgs {
    pid_t parent = 0;
    // Leave crashes to the system's core dumps; otherwise the program dies and is started again at once.
    bool core_dumps = false;
    // Its data memory limit in bytes (RLIMIT_DATA); 0 for none.
    uint64_t memory_limit = 0;
    // Where the code process maps the world.
    WorldPlace place;
    // The one asynchronous system that this process runs, if that is what it's for.
    std::string system;
};
std::string world_arg(const WorldPlace& p);

ProgramArgs parse_program_args(int argc, char** argv);

// From here the program ends with the board process, whichever thread started it, and keeps to its memory.
void begin_program(const ProgramArgs& args);

// Ends the program with a reason the node's log keeps.
[[noreturn]] void quit(const char* fmt, ...);

} // namespace dv::code_process
