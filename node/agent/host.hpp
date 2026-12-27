#pragma once
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include <sys/types.h>

#include "agent/protocol.hpp"
#include "agent/shared_world.hpp"
#include "agent/turns.hpp"
#include "agent/wire.hpp"

namespace dv::code_process {

using Clock = std::chrono::steady_clock;

// A crash restarts the code process at once, then after `again` doubling to `most`; a healthy run resets it (Kubernetes).
struct RestartSettings {
    std::chrono::milliseconds again{500};
    std::chrono::milliseconds most{30000};
    std::chrono::milliseconds healthy{60000};
};

struct HostSettings {
    // The code process executable, and the Clang engine library it loads (empty: the one beside the executable).
    std::string program;
    std::string engine;
    // Largest message one turn carries each way; pages are committed only as they are written.
    size_t turn_bytes = size_t(64) << 20;
    WaitSettings wait;
    RestartSettings restart;
    // Notices kept for the Clang CLI between looks; the oldest go first.
    size_t notices_kept = 64;
    // Code processes leave a core dump when they crash, for debugging the node; their restart then waits for it.
    bool core_dumps = false;
    // How long one snippet may take to compile, or to load in a new process, before the process is ended; a node setting.
    std::chrono::milliseconds compile_deadline{30000};
    // The largest whole answer one turn may give, in parts; past it the code process is ended.
    size_t answer_limit = size_t(1) << 30;
    // The code process's data memory (RLIMIT_DATA, which the shared world does not count) in bytes; 0 for no limit.
    uint64_t memory_limit = 0;
};

// How the code process ended, what each thread was running then (0 when nothing), and which faulted.
struct Crash {
    int status = 0;
    uint64_t running = 0, compiling = 0;
    Faulted faulted = Faulted::None;
    bool in_turn = false;
    // A turn ran past its deadline or broke the protocol, or a snippet ran past its compile deadline, so it was ended.
    bool overdue = false, broken = false, compile_overdue = false;
    // A successor that died while it loaded; the running code process carried on.
    bool successor = false;
    std::string what;
};

// The board process's side of the code process: turns, compiles, restarts after a crash, retiring.
class Host {
public:
    Host(SharedWorld& world, HostSettings settings);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // Starts the code process; nothing waits for it to load.
    void start();
    // Kills the code process and starts none again.
    void stop();
    // Once a step, before anything else in it: when the last step had a turn, wakes the code process for this one's first.
    void wake();
    // Once a step, between turns: notices crashes, restarts when due, attaches, switches to a loaded successor.
    void poll();

    CodeProcessState state() const { return state_; }
    bool attached() const { return state_ == CodeProcessState::Attached; }
    pid_t pid() const;
    size_t starts() const { return starts_; }

    // Where a turn's message is written; valid while attached.
    std::span<std::byte> message();
    // Hands a turn to the code process and takes its whole answer; on Gone or Overdue it has ended and been handled.
    Waited call(uint32_t kind, size_t bytes);
    // How many events of an observers' turn had begun when the code process ended in it.
    size_t begun() const { return begun_; }
    uint32_t answer_kind() const;
    std::span<const std::byte> answer() const;

    // C++ into the board's session, from `agent`; the result comes back through on_compiled. Held while retiring.
    uint64_t compile(std::string source, uint16_t agent);
    // What every new code process loads before it attaches, and the behaviors it must not run.
    const SessionState& session() const { return session_; }
    void set_session(SessionState s) { session_ = std::move(s); }
    // A behavior that crashed the code process; it stays disabled until its code is handed in again.
    bool disabled(uint64_t behavior) const;
    void allow(uint64_t behavior) { std::erase(session_.disabled, behavior); }
    // An observer the board took in, and the agent that wrote it.
    void keep_observer(uint64_t behavior, uint16_t agent);
    // What the board runs of the session now; saved when it differs from what was kept.
    void keep(std::vector<KeptSystem> systems, std::vector<std::string> gone, std::vector<uint16_t> authors_off);

    // A fresh code process loads the session beside the running one and takes over at a step boundary.
    void retire();
    bool retiring() const { return retiring_; }

    // The code process's state, and the notices `agent` has not seen yet; every agent reads them all, each from its place.
    StatusReport look(uint16_t agent = 0);
    // Something the Clang CLI reads at its next look.
    void notice(std::string text);
    // A problem with the code of `agent`, for the agent; every one goes through here.
    void tell(uint16_t agent, const std::string& text);

    // A once() behavior ran, with what it printed: its snippet is answered once all of them have. False when no snippet waits for it.
    bool once_ran(uint64_t behavior, const std::string& output);
    // ... or ended the code process: its snippet's answer fails.
    bool once_failed(uint64_t behavior);

    std::function<void(const CompileResult&)> on_compiled;
    // What a snippet from `agent` asked for, as soon as it compiled.
    std::function<void(const Registered&, uint16_t agent)> on_registered;
    // Every code process that becomes the running one, with what its load did.
    std::function<void(const LoadResult&)> on_loaded;
    std::function<void(const Crash&)> on_crash;
    // The session changed, so whoever keeps it in the world writes it again.
    std::function<void(const SessionState&)> on_session;

private:
    struct Process;
    struct Pending {
        uint64_t id;
        std::string source;
        uint16_t agent;
        Clock::time_point sent_at;
    };
    // Why the board process ended the code process, if it did.
    enum class Ending : uint8_t { Died, TurnOverdue, Broken, Oversize, CompileOverdue, Damaged };

    std::unique_ptr<Process> spawn();
    void restart();
    void pump_running();
    void pump_successor();
    void read(Process& p);
    void attach();
    void become_running(std::unique_ptr<Process> p);
    Waited turn(Process& p, uint32_t kind, size_t bytes, uint64_t until);
    Waited ended(bool in_turn, Ending why);
    std::string describe(Ending why, int status) const;
    // A compile or a load that has run past the compile deadline.
    bool compile_overdue(Process& p);
    void successor_ended(bool overdue);
    std::string finish(std::unique_ptr<Process>& p, Faulted faulted, int& status);
    void reap();
    // Who is to blame, if anyone: the behavior the turn ran, or the snippet being compiled or loaded.
    void blame(const Crash& c, const std::vector<std::string>& loaded);
    void fail_compile(uint64_t id, const std::string& why);
    void session_changed();
    void send_compile(const Pending& c);
    void send_held();
    void requeue(Pending p);
    void no_successor();
    // A snippet whose once() code has not all run: its answer goes back with what that prints.
    struct Awaiting {
        CompileResult result;
        uint32_t left = 0;
    };
    Awaiting* awaiting(uint64_t behavior);
    void answer_ran();
    std::chrono::milliseconds restart_delay() const;

    SharedWorld& world_;
    HostSettings settings_;
    CodeProcessState state_ = CodeProcessState::Stopped;
    std::unique_ptr<Process> now_, next_;
    // Processes still writing a core dump; reaped once they end.
    std::vector<std::unique_ptr<Process>> dying_;
    bool retiring_ = false;
    SessionState session_;
    struct Notice {
        uint64_t seq;
        std::string text;
    };
    std::deque<Notice> notices_;
    uint64_t next_notice_ = 1;
    // Each agent's first notice not yet seen.
    std::map<uint16_t, uint64_t> seen_notices_;
    // An answer that came in parts, put together.
    std::vector<std::byte> whole_answer_;
    bool in_parts_ = false, answered_ = false;
    // Whether there was a turn since the last wake().
    bool had_turn_ = false;
    size_t begun_ = 0;
    // Sent to the running process and not answered yet, then held while retiring, in order.
    std::deque<Pending> sent_, held_;
    // How many at the front of held_ were sent once already, to a process that did not compile them.
    size_t requeued_ = 0;
    std::vector<Awaiting> awaiting_once_;
    // How the last code process ended.
    std::string last_end_;
    uint64_t next_compile_ = 1;
    size_t starts_ = 0;
    uint32_t crashes_in_a_row_ = 0;
    Clock::time_point restart_at_;
};

} // namespace dv::code_process
