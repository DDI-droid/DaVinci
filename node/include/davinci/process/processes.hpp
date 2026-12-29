#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "davinci/input.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/process/keeper.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {
class SharedWorld;
}

namespace dv::process {

class WindowInput;

// dv.processes: has the keeper make each program match what its entity asks for, and writes beside it what the program is doing.
class Processes {
public:
    // After a board loads every program is stopped, until code asks for it again. Programs can connect to a board that is in shared memory.
    explicit Processes(World& w, SupervisorSettings settings = {}, const code_process::SharedWorld* shared = nullptr, Windows windows = {});
    // Stops every program.
    ~Processes();
    Processes(const Processes&) = delete;
    Processes& operator=(const Processes&) = delete;

private:
    void step();
    // Whether the program is in this machine's own tree, the only ones it runs.
    bool runs_here(Id program);
    std::vector<Id> programs();
    void reset(Id program);
    void want(Id program, Wanted wanted);
    void take(const RunNews& run);
    void ask(Id program);
    std::map<Id, DeviceWish> devices_under(Id program);
    void read_devices();
    void move_control(Id device, const input::Input& in);
    void connect_programs();
    // Who wrote what the program's entity asks for in this step.
    Author asker(Id program);

    World& w_;
    Keeper keeper_;
    std::unique_ptr<WindowInput> window_input_;
    // What each program's entity asked for last.
    std::map<Id, Wish> asked_;
    uint64_t askings_ = 0;
    // Every device plugged in now, by its entity; the keeper has the devices themselves.
    std::map<Id, std::weak_ptr<UhidDevice>> plugged_;
    // The board's memory, for the programs that connect; how many did.
    const code_process::SharedWorld* shared_;
    uint64_t connected_ = 0;
    std::map<Id, Fd> channels_;
    // In whose name each program works on the board.
    std::map<Id, Author> askers_;
};

} // namespace dv::process
