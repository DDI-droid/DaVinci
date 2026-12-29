#pragma once
#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/process/cgroup.hpp"
#include "davinci/process/supervisor.hpp"

// The board processes the node process has started: each is watched, and started again from its save after a crash.
namespace dv::node_process {

class BoardProcesses {
public:
    // A board that ended by itself or couldn't be started, and its exit code.
    struct Ended {
        std::uint64_t board = 0;
        int code = 0;
    };

    // `command` starts a board process once its own arguments follow. The boards listen at `host`, on the free ports from this one on, or where the system puts them if it is 0.
    BoardProcesses(std::vector<std::string> command, std::string host, std::uint16_t first_port);

    // Has the board's process started by the next poll unless it has one.
    void open(std::uint64_t board, const std::string& folder);
    // Where the board listens; 0 while it doesn't.
    std::uint16_t port(std::uint64_t board) const;
    // Hears what the processes tell and starts those again that crashed, without waiting.
    std::vector<Ended> poll();
    // Ends every board once it is saved; the exit code of one that failed to, else 0.
    int stop();

private:
    using Clock = std::chrono::steady_clock;
    struct Process {
        std::uint64_t board = 0;
        std::string folder;
        std::uint16_t port = 0;
        bool listens = false;
        pid_t pid = 0; // 0 while it waits to be started.
        int told = -1; // The pipe it tells its port through.
        std::optional<process::Cgroup> group; // Holds the board process and its programs.
        Clock::time_point starts{};
        std::chrono::milliseconds pause{0};
    };
    std::uint16_t free_port() const;
    // False, once it has said why, when it can't.
    bool start(Process& p);
    void crashed(Process& p, int status);

    std::vector<std::string> command_;
    std::string host_;
    std::uint16_t first_port_;
    // The cgroup this machine gave the node, shared out to the boards; null where it gave none, and then no board can start programs.
    std::unique_ptr<process::Supervisor> cgroup_;
    std::vector<Process> processes_;
};

} // namespace dv::node_process
