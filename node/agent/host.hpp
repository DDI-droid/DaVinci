#pragma once
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <sys/types.h>

#include "agent/protocol.hpp"
#include "agent/shared_world.hpp"
#include "agent/turns.hpp"
#include "agent/wire.hpp"

namespace dv::agent {

using Clock = std::chrono::steady_clock;

// A crashed agent restarts at once, then after `again` doubling to `most`; a `healthy` run resets it (Kubernetes).
struct RestartSettings {
    std::chrono::milliseconds again{500};
    std::chrono::milliseconds most{30000};
    std::chrono::milliseconds healthy{60000};
};

struct HostSettings {
    // The agent executable, and the Clang engine library it loads (empty: the one beside the executable).
    std::string program;
    std::string engine;
    // Largest message one turn carries each way; pages are committed only as they are written.
    size_t turn_bytes = size_t(64) << 20;
    WaitSettings wait;
    RestartSettings restart;
};

enum class AgentState : uint8_t { Starting, Attached, Waiting, Stopped };

// How an agent process ended, and the behavior it was running then (0 when none).
struct Crash {
    int status = 0;
    uint64_t running = 0;
    bool in_turn = false;
    // A successor that died while it loaded; the running agent process carried on.
    bool successor = false;
    std::string what;
};

// The main process's side of a board's agent process: turns, compiles, restarts after a crash, retiring.
class Host {
public:
    Host(SharedWorld& world, HostSettings settings);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // Starts the agent process; nothing waits for it to load.
    void start();
    // Kills the agent process and starts none again.
    void stop();
    // Once a step, between turns: notices crashes, restarts when due, attaches, switches to a loaded successor.
    void poll();

    AgentState state() const { return state_; }
    bool attached() const { return state_ == AgentState::Attached; }
    pid_t pid() const;
    size_t starts() const { return starts_; }

    // Where a turn's message is written; valid while attached.
    std::span<std::byte> message();
    // Hands the agent a turn; Gone when it died during it, and the crash has been handled.
    Waited call(uint32_t kind, size_t bytes);
    uint32_t answer_kind() const;
    std::span<const std::byte> answer() const;

    // C++ into the board's session, from `agent`; the result comes back through on_compiled. Held while retiring.
    uint64_t compile(std::string source, uint16_t agent);
    // The snippets that compiled, in order: what every new agent process compiles before it attaches.
    const std::vector<std::string>& session() const { return session_; }
    void set_session(std::vector<std::string> snippets) { session_ = std::move(snippets); }

    // A fresh agent process loads the session beside the running one and takes over at a step boundary.
    void retire();
    bool retiring() const { return retiring_; }

    std::function<void(const CompileResult&)> on_compiled;
    // Every agent process that becomes the running one, with what its load did.
    std::function<void(const LoadResult&)> on_loaded;
    std::function<void(const Crash&)> on_crash;

private:
    struct Process;
    struct Pending {
        uint64_t id;
        std::string source;
        uint16_t agent;
    };

    std::unique_ptr<Process> spawn();
    void read(Process& p, bool& ready, LoadResult& loaded);
    void become_running(std::unique_ptr<Process> p);
    void ended(bool in_turn);
    void successor_ended();
    void send_compile(const Pending& c);
    void send_held();
    std::chrono::milliseconds restart_delay() const;

    SharedWorld& world_;
    HostSettings settings_;
    AgentState state_ = AgentState::Stopped;
    std::unique_ptr<Process> now_, next_;
    bool retiring_ = false;
    std::vector<std::string> session_;
    // Sent to the running process and not answered yet, then held while retiring, in order.
    std::deque<Pending> sent_, held_;
    uint64_t next_compile_ = 1;
    size_t starts_ = 0;
    uint32_t crashes_in_a_row_ = 0;
    Clock::time_point restart_at_;
};

} // namespace dv::agent
