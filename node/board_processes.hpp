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

    // `command` starts a board process once its own arguments follow. The boards listen on the free ports from this one on, or where the system puts them if it is 0; see listen_at.
    BoardProcesses(std::vector<std::string> command, bool all_interfaces, std::uint16_t first_port);

    // Has the board's process started by the next poll unless it has one. On a machine that has joined a main node `main_node` is where the board is reached there, "host:port,host:port#key", and a process that knows another place is told.
    void open(std::uint64_t board, const std::string& folder, const std::string& main_node = {});
    // Where the board listens; 0 while it doesn't.
    std::uint16_t port(std::uint64_t board) const;
    // Where a board that listens is reached from outside, "ip:port"; empty while its router gives it no port.
    std::string outside(std::uint64_t board) const;
    // Boards whose live network has this device connected.
    std::vector<std::uint64_t> boards_for(const std::string& key) const;
    // The router's UPnP description, if it needs one: a board started from now on asks there at once instead of looking for a router.
    void ask_router_at(const std::string& upnp_root_url) { upnp_root_url_ = upnp_root_url; }
    // Hears what the processes tell and starts those again that crashed, without waiting.
    std::vector<Ended> poll();
    // Ends every board once it is saved; the exit code of one that failed to, else 0.
    int stop();

private:
    using Clock = std::chrono::steady_clock;
    struct Process {
        std::uint64_t board = 0;
        std::string folder, main_node;
        std::uint16_t port = 0;
        bool listens = false;
        std::string outside;
        std::vector<std::string> peers;
        pid_t pid = 0; // 0 while it waits to be started.
        int channel = -1; // The socket it tells through where it is reached, and hears through where the main node's board is.
        std::optional<process::Cgroup> group; // Holds the board process and its programs.
        Clock::time_point starts{};
        std::chrono::milliseconds pause{0};
    };
    const Process* listening(std::uint64_t board) const;
    std::uint16_t free_port() const;
    // False, once it has said why, when it can't.
    bool start(Process& p);
    void crashed(Process& p, int status);

    std::vector<std::string> command_;
    bool all_interfaces_;
    std::uint16_t first_port_;
    std::string upnp_root_url_;
    // The cgroup this machine gave the node, shared out to the boards; null where it gave none, and then no board can start programs.
    std::unique_ptr<process::Supervisor> cgroup_;
    std::vector<Process> processes_;
};

} // namespace dv::node_process
