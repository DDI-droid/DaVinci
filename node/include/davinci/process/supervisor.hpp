#pragma once
#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/process/cgroup.hpp"
#include "davinci/process/fd.hpp"
#include "davinci/process/launch.hpp"
#include "davinci/process/uhid_device.hpp"

// Process trees in their own cgroups and namespaces, tracked by pidfd and paused through the freezer; one owner thread.
namespace dv::process {

// One launched process tree, by a number never reused while the supervisor lives.
struct Handle {
    uint64_t v = 0;
    explicit operator bool() const { return v != 0; }
    bool operator==(const Handle&) const = default;
};

enum class State : uint8_t { Running, Pausing, Paused, Resuming, Stopping, Ended };

// How the main process ended: an exit code or the signal that killed it, unless another waiter took the status.
struct ExitStatus {
    int code = 0;
    int signal = 0;
    bool reaped_elsewhere = false;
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
    // davinci-launch; empty uses the one beside the running program.
    std::string launcher;
    // davinci-compositor; empty uses the one beside the running program.
    std::string compositor;
    // Where Python programs find `import davinci`; empty uses `python` beside the running program.
    std::string python;
    // How long the destructor waits, in all, for the killed trees to empty.
    std::chrono::milliseconds drain_wait{5000};
    // How long a launch waits for davinci-launch to start the app or report why it could not.
    std::chrono::milliseconds launch_wait{5000};
    // The same for a program with a display, whose compositor first loads the machine's graphics driver, seconds from a cold disk.
    std::chrono::milliseconds display_wait{30000};
};

// Names under the delegated root.
constexpr const char* kNodeLeaf = "node";
constexpr const char* kAppsGroup = "apps";

class Supervisor {
public:
    // Takes over the delegated cgroup, or returns nullptr with `error` set; trees an earlier run left are killed.
    static std::unique_ptr<Supervisor> open(const SupervisorSettings& settings, std::string* error = nullptr);
    ~Supervisor();
    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;

    // The input devices are plugged in before the app starts.
    Launched launch(const LaunchSpec& spec, const std::vector<std::shared_ptr<UhidDevice>>& devices = {});

    bool pause(Handle h);
    bool resume(Handle h);
    // SIGTERM and SIGCONT to every process in the tree, then SIGKILL to what is left after the grace.
    bool stop(Handle h);
    bool stop(Handle h, std::chrono::milliseconds grace);
    bool kill(Handle h);
    // Stops every tree, and returns once all have ended or their graces are over.
    void stop_all();
    // Why the limits could not be applied, or nothing.
    std::optional<std::string> set_limits(Handle h, const Limits& limits);

    State state(Handle h) const;
    std::optional<Usage> usage(Handle h) const;
    // The node's non-blocking end of a channel, owned by the supervisor until the tree ends; -1 if there is none.
    int channel(Handle h, const std::string& name) const;
    // Shows a running or paused tree one more input device; why it could not, or nothing.
    std::optional<std::string> plug(Handle h, const std::shared_ptr<UhidDevice>& device);
    // Takes an input device away from the tree and lets go of it; why the tree still lists it, or nothing.
    std::optional<std::string> unplug(Handle h, const UhidDevice& device);
    std::optional<pid_t> main_pid(Handle h) const;
    std::optional<std::string> cgroup_path(Handle h) const;
    size_t live() const;

    // Readable when poll() has work; for the node's own event loop.
    int fd() const { return epoll_.get(); }
    // Handles what is ready, waiting up to timeout_ms (0 never blocks, -1 waits), and appends the events in order.
    void poll(int timeout_ms, std::vector<Event>& out);
    // Trees an earlier run left that open() killed; poll() removes their cgroups once they empty.
    size_t leftovers_killed() const { return leftovers_killed_; }

private:
    struct Proc;
    Supervisor(Cgroup root, Cgroup apps, SupervisorSettings settings);

    Proc* find(Handle h) const;
    bool init_fds();
    void kill_leftovers();
    void drain_all();
    void remove_tree(const Cgroup& parent, const std::string& name) const;
    std::unique_ptr<Proc> new_proc(std::string& error);
    std::optional<std::string> ready(Proc& p, const std::shared_ptr<UhidDevice>& device);
    std::optional<std::string> refuses_devices(const Proc* p) const;
    std::optional<std::string> update_input_devices(Proc& p, bool add, const std::vector<std::string>& nodes);
    std::optional<std::string> spawn(Proc& p, const LaunchSpec& spec);
    void abandon(Proc& p);
    bool kill_all(Proc& p);
    void retry_reap_later(Proc& p);
    void on_reap_retry(Proc& p, std::vector<Event>& out);
    bool watch(Proc& p);
    void notify(Event ev);
    void on_pidfd(Proc& p, std::vector<Event>& out);
    void on_cgroup_change(Proc& p, std::vector<Event>& out);
    void check_oom(Proc& p, std::vector<Event>& out);
    void on_grace_over(Proc& p);
    void signal_tree(Proc& p, int sig);
    void begin_stop(Proc& p, std::chrono::milliseconds grace);
    bool arm_grace(Proc& p, std::chrono::milliseconds grace);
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

// Kills the trees of a supervisor whose process crashed, for a process it had moved into the node's leaf.
void kill_trees_left_behind();

} // namespace dv::process
