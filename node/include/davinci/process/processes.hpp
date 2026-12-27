#pragma once
#include "davinci/lib/process.hpp"
#include "davinci/process/supervisor.hpp"
#include "davinci/world.hpp"

namespace dv::process {

// dv.processes: each step it compares what is written on each program's entity with what runs, has its keeper make them match, and writes beside it what the program is doing.
class Processes {
public:
    // After a board loads every program is stopped, until code asks for it again.
    explicit Processes(World& w, SupervisorSettings settings = {});
    // Stops every program.
    ~Processes();
    Processes(const Processes&) = delete;
    Processes& operator=(const Processes&) = delete;
};

} // namespace dv::process
