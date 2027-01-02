#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>
#include <sys/types.h>

#include "agent/agent_components.hpp"
#include "agent/agent_process.hpp"
#include "agent/child_process.hpp"
#include "agent/protocol.hpp"
#include "agent/shared_world.hpp"
#include "agent/turns.hpp"

namespace dv::code_process {

struct HostSettings {
    // The code process's executable, and the agent process's.
    std::string program;
    std::string agent_program;
    // Maker locations are captured with node settings, not chosen by an agent.
    MakerPlaces makers = maker_places_from_environment();
    // A joined node loads code but does not compile or run an agent.
    bool with_agent = true;
    // Largest message one turn carries each way; pages are committed only as they are written.
    size_t turn_bytes = size_t(64) << 20;
    WaitSettings wait;
    // How many threads run agents' systems that don't clash.
    uint32_t threads = threads_for_systems();
    RestartSettings restart;
    // Notices kept for the Clang CLI between looks, so many of each agent's; the oldest go first.
    size_t notices_kept = 64;
    // Both leave a core dump when they crash, for debugging the node.
    bool core_dumps = false;
    // How long one snippet may take to compile, and then to start, before what does it is ended; a node setting.
    std::chrono::milliseconds compile_deadline{30000};
    // The largest whole answer one turn may give, in parts; past it the code process is ended.
    size_t answer_limit = size_t(1) << 30;
    // A code process's data memory (RLIMIT_DATA, which the shared world does not count) in bytes; 0 for no limit.
    uint64_t memory_limit = 0;
};

// How the code process ended, what each thread was running then (0 when nothing), and which faulted.
struct Crash {
    int status = 0;
    uint64_t running = 0, loading = 0;
    Faulted faulted = Faulted::None;
    bool in_turn = false;
    // A turn ran past its deadline or broke the protocol, or a snippet took too long to start, so it was ended.
    bool overdue = false, broken = false, load_overdue = false;
    // A successor that died while it loaded; the running code process carried on.
    bool successor = false;
    std::string what;
};

// The board process's side of agents' code: turns of the code process, snippets on their way into it, restarts after a crash, retiring.
class Host {
public:
    Host(SharedWorld& world, HostSettings settings);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // Starts both processes; nothing waits for them.
    void start();
    // Kills them and starts none again.
    void stop();
    // Once a step, before anything else in it: when the last step had a turn, wakes the code process for this one's first.
    void wake();
    // Once a step, between turns: notices crashes, restarts when due, attaches, switches to a loaded successor.
    void poll();

    CodeProcessState state() const { return state_; }
    // Whether it takes turns now: not once one of those that are out has failed.
    bool attached() const { return state_ == CodeProcessState::Attached && !failed_; }
    bool ready_for_turns() const { return attached() && (settings_.with_agent || !retiring_); }
    bool has_agent() const { return settings_.with_agent; }
    // Existing systems can run while a remote successor loads; new code waits for it.
    bool ready_for_system(uint64_t behavior) const;
    pid_t pid() const;
    size_t starts() const { return starts_; }
    const AgentProcess& agent_process() const { return agent_; }

    // How many of its threads take turns, and where the message of a turn is written; valid while attached.
    uint32_t threads() const { return settings_.threads; }
    std::span<std::byte> message(uint32_t thread = 0);
    // Hands a turn to the code process and takes its whole answer; on Gone or Overdue it has ended and been handled.
    Waited call(uint32_t kind, size_t bytes);
    // The same for several at once, each on a thread that has none, and then the answer that comes next, with whose it is. Of one that failed it tells last, when all others have answered or failed too.
    void start(uint32_t thread, uint32_t kind, size_t bytes);
    Waited wait(uint32_t& thread);
    // How many events of an observers' turn had begun when the code process ended in it.
    size_t begun() const { return begun_; }
    uint32_t answer_kind() const;
    std::span<const std::byte> answer() const;

    // C++ into the board's session, from `agent`; what became of it comes back through on_compiled. Held while retiring.
    uint64_t compile(std::string source, uint16_t agent);
    // What every new code process loads before it attaches, and the behaviors it must not run.
    const SessionState& session() const { return session_; }
    void set_session(SessionState s);
    // Null while the processor's code is being compiled; a failure is returned in why.
    const std::vector<std::byte>* target_code(uint8_t processor, uint32_t snippet, std::string& why);
    std::string target_build(uint8_t processor) const;
    // Those of the board, which a snippet can give other fields.
    void set_components(AgentComponents* components) { components_ = components; }
    // A behavior that crashed the code process; it stays disabled until its code is handed in again.
    bool disabled(uint64_t behavior) const;
    void allow(uint64_t behavior) { std::erase(session_.disabled, behavior); }
    void disable(uint64_t behavior);
    // Runs a behavior in a process of its own, beside the steps; it starts once the session's code counts for that program.
    AsyncStart asynchronous(uint64_t behavior);
    // Runs one of the agents' own systems in the agent process, by the name it has there.
    AsyncStart in_agent_process(const std::string& system) { return agent_.run(system); }
    // What the board runs of the session now; saved when it differs from what was kept.
    void keep(std::vector<KeptSystem> systems, std::vector<KeptObserver> observers, std::vector<std::string> gone, std::vector<std::string> gone_observers,
              std::vector<uint16_t> authors_off);

    // A fresh code process loads the session beside the running one and takes over at a step boundary.
    void retire();
    bool retiring() const { return retiring_; }

    // The code process's state, and the notices `agent` has not seen yet; every agent reads them all, each from its place.
    StatusReport look(uint16_t agent = 0);
    // Something the Clang CLI reads at its next look.
    void notice(const std::string& text);
    // A problem with the code of `agent`, for the agent; every one goes through here.
    void tell(uint16_t agent, const std::string& text);

    // Run-once code ran, with what it printed, or won't, with the reason: its snippet is answered once all of it has. False when no snippet waits for it.
    bool once_ran(uint64_t behavior, const std::string& output);
    // ... or ended the code process: its snippet's answer fails.
    bool once_failed(uint64_t behavior);

    std::function<void(const CompileResult&)> on_compiled;
    // What a snippet from `agent` asked for, as soon as it started.
    std::function<void(const Registered&, uint16_t agent)> on_registered;
    // What a turn of `agent` asked for, at its place among what else the turn changed.
    std::function<void(const Registered&, uint16_t agent)> on_asked;
    // The snippets whose code runs on iPads, without what the agent's `asked` replaces there.
    std::function<std::set<uint32_t>(const Registered& asked, uint16_t agent)> runs_on_ipads;
    // Code on the board was replaced by new code for these behaviors, such as for a component's new fields.
    std::function<void(const std::set<uint64_t>& behaviors)> on_new_code;
    // Every code process that becomes the running one, with what its load did.
    std::function<void(const LoadResult&)> on_loaded;
    std::function<void(const Crash&)> on_crash;
    std::function<void(const std::string&)> on_wrong_build;
    // This part of the session changed, so whoever keeps it in the world writes it again.
    std::function<void(const SessionState&, SessionPart)> on_session;

private:
    struct Process;
    struct Pending {
        uint64_t id;
        std::string source;
        uint16_t agent;
        // It waited once until the board's code was compiled again.
        bool waited = false;
    };
    // The snippet that is compiled, then started; the next one waits, because it may use this one's names.
    struct UnderWay {
        Pending what;
        std::optional<CompiledCode> code;
        // Since when the code process has it; it goes to the next one if that ends without being to blame.
        std::optional<Clock::time_point> sent;
        // All of it is there, and runs once it takes over.
        std::optional<CompileResult> started;
    };
    // Why the board process ended the code process, if it did.
    enum class Ending : uint8_t { Died, TurnOverdue, Broken, Oversize, LoadOverdue };

    std::unique_ptr<Process> spawn();
    void restart();
    void pump_running();
    void pump_successor();
    void read(Process& p);
    void meet(Process& p, const Hello& hello);
    void load(Process& p);
    void recompiled(CompiledCode all);
    void target_compiled(uint8_t processor, CompiledCode all);
    void start_target();
    void attach();
    void become_running(std::unique_ptr<Process> p);
    // The rest of an answer that comes in parts; why the turn failed, if it did.
    std::optional<Ending> take_answer(Process& p, Turns& turns, Waited first);
    Waited ended(bool in_turn, Ending why, uint32_t thread = 0);
    std::string describe(Ending why, int status) const;
    // A snippet has been starting for longer than the compile deadline.
    bool load_overdue(Process& p);
    void successor_ended(bool overdue);
    std::string finish(std::unique_ptr<Process>& p, Faulted faulted, int& status);
    // Who is to blame, if anyone: the behavior the turn ran, or the snippet that was starting.
    void blame(const Crash& c, const std::vector<std::string>& loaded);
    void session_changed(SessionPart part);
    // Hands on the snippet under way, or takes up the next.
    void go_on();
    void compiled(CompiledCode code);
    void started(CompileResult r);
    void take_over();
    void taken_over(const compiler::Code& code);
    void tell_unused(const std::vector<compiler::Unfit>& unfit);
    // Why what has started can't take over; empty when it can.
    std::string why_not();
    std::string misfits(const std::vector<compiler::Unfit>& unfit) const;
    // The snippet under way comes to nothing, and its author learns why.
    void failed(const std::string& why, const std::string& output = {});
    // A snippet whose once() code has not all run: its answer goes back with what that prints.
    struct Awaiting {
        CompileResult result;
        uint32_t left = 0;
    };
    Awaiting* awaiting(uint64_t behavior);
    void answer_ran();

    CompileRequest request() const;
    KeptSnippet* snippet(uint32_t id);
    // The behaviors the board runs, without those that `asked` replaces for this agent.
    std::set<uint64_t> in_use(const Registered& asked = {}, uint16_t agent = 0) const;
    void set_code(KeptSnippet& s, const compiler::Code& code, std::vector<std::byte> bytes);
    // Returns the behaviors that this is code of.
    std::set<uint64_t> set_codes(std::vector<std::vector<std::byte>> codes);
    // False when that is what it had.
    bool set_behaviors(const Registered& registered);
    void rest(KeptSnippet& s);
    void rest_finished();
    // Snippets with code, each after those it needs: all of them, or without what has finished.
    std::vector<KeptSnippet*> to_load(bool finished_too);
    std::vector<KeptSnippet*> with_needs(const std::function<bool(const KeptSnippet&)>& wanted);

    SharedWorld& world_;
    HostSettings settings_;
    CodeProcessState state_ = CodeProcessState::Stopped;
    std::unique_ptr<Process> now_, next_;
    // Processes still writing a core dump; reaped once they end.
    std::vector<std::unique_ptr<Process>> dying_;
    Restarts restarts_;
    bool retiring_ = false;
    uint64_t session_version_ = 0;
    SessionState session_;
    struct Target {
        std::map<uint32_t, std::vector<std::byte>> code;
        std::map<uint32_t, std::string> errors;
        std::map<uint32_t, uint32_t> revisions, compiling_revisions;
        std::set<uint32_t> requested, compiling_ids;
        std::string build;
    };
    std::array<Target, 3> targets_;
    std::map<uint32_t, uint32_t> revisions_;
    AgentProcess agent_;
    AgentComponents* components_ = nullptr;
    // The build the snippets are being compiled again for.
    std::string next_build_;
    struct Notice {
        uint64_t seq;
        uint16_t agent;
        std::string text;
    };
    std::deque<Notice> notices_;
    uint64_t next_notice_ = 1;
    // Each agent's first notice not yet seen.
    std::map<uint16_t, uint64_t> seen_notices_;
    // The turns that are out, the first that failed, and the last that was answered.
    std::vector<Turns*> out_;
    std::optional<std::pair<uint32_t, Ending>> failed_;
    const Turns* answered_ = nullptr;
    // An answer that came in parts, put together.
    std::vector<std::byte> whole_answer_;
    bool in_parts_ = false;
    // Whether there was a turn since the last wake().
    bool had_turn_ = false;
    size_t begun_ = 0;
    std::optional<UnderWay> under_way_;
    std::deque<Pending> held_;
    std::vector<Awaiting> awaiting_once_;
    // How the last code process ended.
    std::string last_end_;
    uint64_t next_compile_ = 1;
    size_t starts_ = 0;
};

} // namespace dv::code_process
