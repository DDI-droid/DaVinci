#pragma once
// A board with dv.processes on it, as the board process sets it up.
#include <signal.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "davinci/lib/board.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/process/processes.hpp"
#include "rig.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

namespace dv::process::test {

// Longer than anything a program was asked to do takes, for what must not happen.
constexpr std::chrono::milliseconds kQuietTime{300};
constexpr std::chrono::milliseconds kBetweenSteps{2};

struct BoardRig {
    std::unique_ptr<World> world;
    board::Library library{*world};
    Id root = library.open();
    ScratchDir dir;
    std::unique_ptr<Processes> processes;
    std::chrono::steady_clock::duration longest_step{0};

    explicit BoardRig(std::unique_ptr<World> w = test_world(0, size_t(1) << 30), SupervisorSettings settings = Rig::settings(), TakeFrames frames = {})
        : world(std::move(w)), processes(std::make_unique<Processes>(*world, std::move(settings), nullptr, std::move(frames))) {}

    bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = kWait) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            const auto before = std::chrono::steady_clock::now();
            world->step();
            longest_step = std::max(longest_step, std::chrono::steady_clock::now() - before);
            std::this_thread::sleep_for(kBetweenSteps);
        }
        return true;
    }
    void run_for(std::chrono::milliseconds time) {
        until([] { return false; }, time);
    }

    LaunchSpec shell(const std::string& script, const std::string& log) const {
        LaunchSpec spec;
        spec.argv = {"/bin/sh", "-c", script};
        spec.log = dir.path + "/" + log;
        return spec;
    }
    // A program's entity, as agents' code makes it.
    Id program(const LaunchSpec& spec, Wanted wanted = Wanted::Running, Id parent = {}) {
        const Id id = world->create(parent ? parent : root);
        world->set(id, DaVinciProcess{store(*world, spec), wanted});
        return id;
    }
    void want(Id program, Wanted wanted) {
        DaVinciProcess asked = *world->get<DaVinciProcess>(program);
        asked.wanted = wanted;
        world->set(program, asked);
    }
    Wanted wanted(Id program) const { return world->get<DaVinciProcess>(program)->wanted; }
    // What its entity says the program is doing; nothing before it was first started.
    const ProcessState* state(Id program) const { return world->get<ProcessState>(program); }
    bool reaches(Id program, Doing doing) {
        return until([&] { return state(program) && state(program)->doing == doing; });
    }

    // Whether the log gets longer within the time.
    bool grows(const std::string& log, std::chrono::milliseconds within = kWait) {
        const size_t was = slurp(log).size();
        return until([&] { return slurp(log).size() > was; }, within);
    }
};

inline bool exists(pid_t pid) { return ::kill(pid, 0) == 0 || errno != ESRCH; }

} // namespace dv::process::test
