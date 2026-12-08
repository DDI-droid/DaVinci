#pragma once
#include <sys/types.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/process/cgroup.hpp"
#include "davinci/process/fd.hpp"
#include "davinci/process/launch.hpp"

// Launches process trees, each in its own cgroup and tracked by pidfd; pauses them through the cgroup freezer.
// The node runs in a cgroup delegated to it (a systemd unit with Delegate=yes). Not thread-safe: one thread owns it.
namespace dv::process {

// One launched process tree, by a number never reused while the supervisor lives.
struct Handle {
    uint64_t v = 0;
    explicit operator bool() const { return v != 0; }
    bool operator==(const Handle&) const = default;
    auto operator<=>(const Handle&) const = default;
};

enum class State : uint8_t { Running, Pausing, Paused, Resuming, Stopping, Ended };

// How the main process ended: an exit code, or the signal that killed it.
struct ExitStatus {
    int code = 0;
    int signal = 0;
    bool operator==(const ExitStatus&) const = default;
};

struct Event {
    enum class Kind : uint8_t { MainExited, Paused, Resumed, OutOfMemory, Ended };
    Handle process;
    Kind kind = Kind::Ended;
    ExitStatus status;      // MainExited and Ended
    bool requested = false; // Ended: by stop or kill
    uint64_t oom_kills = 0; // OutOfMemory and Ended: processes the OOM killer took so far
};

struct Usage {
    uint64_t memory = 0;
    uint64_t memory_peak = 0;
    uint64_t cpu_us = 0;
    uint64_t pids = 0;
};

struct Launched {
    Handle handle;
    std::string error;
};

struct SupervisorSettings {
    // The delegated cgroup; empty uses the process's own, or its parent when that is already the node's leaf.
    std::string root;
    // How long open() and the destructor wait for killed trees to empty.
    std::chrono::milliseconds drain_wait{5000};
};

// Names under the delegated root.
constexpr const char* kNodeLeaf = "node";
constexpr const char* kAppsGroup = "apps";

class Supervisor {
public:
    // Takes over the delegated cgroup: moves its processes into the node's leaf, enables the controllers, and kills
    // trees an earlier run left behind. Returns nullptr with `error` set when the cgroup is not usable.
    static std::unique_ptr<Supervisor> open(const SupervisorSettings& settings, std::string* error = nullptr);
    ~Supervisor();
    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;

    Launched launch(const LaunchSpec& spec);

    bool pause(Handle h);
    bool resume(Handle h);
    // SIGTERM to every process in the tree, then SIGKILL to what is left after the spec's grace or `grace`.
    bool stop(Handle h);
    bool stop(Handle h, std::chrono::milliseconds grace);
    bool kill(Handle h);
    bool set_limits(Handle h, const Limits& limits);

    State state(Handle h) const;
    std::optional<Usage> usage(Handle h) const;
    // The node's end of a channel, owned by the supervisor until the tree ends; -1 if there is none.
    int channel(Handle h, const std::string& name) const;
    std::optional<pid_t> main_pid(Handle h) const;
    std::optional<std::string> cgroup_path(Handle h) const;
    size_t live() const { return procs_.size(); }

    // Readable when poll() has work; for the node's own event loop.
    int fd() const { return epoll_.get(); }
    // Handles what is ready, waiting up to timeout_ms (0 never blocks, -1 waits), and appends the events.
    void poll(int timeout_ms, std::vector<Event>& out);
    // Trees an earlier run left that open() killed.
    size_t leftovers_killed() const { return leftovers_killed_; }

private:
    struct Proc;
    Supervisor(Cgroup root, Cgroup apps, SupervisorSettings settings);

    Proc* find(Handle h) const;
    bool init_fds();
    void kill_leftovers();
    bool drain(const Cgroup& group) const;
    void remove_tree(const Cgroup& parent, const std::string& name) const;
    std::optional<std::string> spawn(Proc& p, const LaunchSpec& spec);
    bool watch(Proc& p);
    void notify(Event ev);
    void on_pidfd(Proc& p, std::vector<Event>& out);
    void on_cgroup_change(Proc& p, std::vector<Event>& out);
    void on_grace_over(Proc& p);
    void signal_tree(Proc& p, int sig);
    void begin_stop(Proc& p, std::chrono::milliseconds grace);
    bool ended(const Proc& p) const;
    void finish(Proc& p, std::vector<Event>& out);
    void release(Proc& p);
    void read_inotify(std::vector<uint64_t>& changed);

    Cgroup root_;
    Cgroup apps_;
    SupervisorSettings settings_;
    Fd epoll_;
    Fd inotify_;
    Fd wake_;
    uint64_t next_ = 1;
    size_t leftovers_killed_ = 0;
    std::map<uint64_t, std::unique_ptr<Proc>> procs_;
    std::map<int, uint64_t> watches_;
    std::vector<Event> pending_;
};

} // namespace dv::process
