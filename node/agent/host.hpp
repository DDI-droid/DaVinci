#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include <sys/types.h>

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
    std::string what;
};

// The main process's side of one board's agent process: starts it, hands it turns, notices a crash and restarts it.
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
    // Once a step: notices a crash, restarts when due, attaches a loaded agent and passes on its messages.
    void poll();

    AgentState state() const { return state_; }
    bool attached() const { return state_ == AgentState::Attached; }
    pid_t pid() const { return pid_; }
    size_t starts() const { return starts_; }

    // Where a turn's message is written; valid while attached.
    std::span<std::byte> message() { return turns_->message(); }
    // Hands the agent a turn; Gone when it died during it, and the crash has been handled.
    Waited call(uint32_t kind, size_t bytes);
    uint32_t answer_kind() const { return turns_->answer_kind(); }
    std::span<const std::byte> answer() const { return turns_->answer(); }

    // Queues a control frame for the agent process, written as its socket takes it; false when none is running.
    bool send(uint32_t kind, std::span<const std::byte> body);

    // What each agent process compiles before it attaches: the snippets that make up the board's session.
    std::function<std::vector<std::string>()> session;
    std::function<void(const Frame&)> on_message;
    std::function<void(const Crash&)> on_crash;

private:
    void spawn();
    bool alive();
    void ended(bool in_turn);
    void close_process();
    std::chrono::milliseconds restart_delay() const;

    SharedWorld& world_;
    HostSettings settings_;
    AgentState state_ = AgentState::Stopped;
    pid_t pid_ = 0;
    int pidfd_ = -1, control_ = -1;
    std::unique_ptr<Turns> turns_;
    FrameReader reader_;
    FrameWriter writer_;
    size_t starts_ = 0;
    uint32_t crashes_in_a_row_ = 0;
    Clock::time_point started_at_, restart_at_;
};

} // namespace dv::agent
