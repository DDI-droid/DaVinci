#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <sys/types.h>

#include "agent/async_process.hpp"
#include "agent/child_process.hpp"
#include "agent/protocol.hpp"

namespace dv::code_process {

struct MakerPlace { std::string file, address; };
struct MakerPlaces { MakerPlace claude, openai; std::string folder{}; };
MakerPlaces maker_places_from_environment();

// A snippet's compiled code without its library: what later code can use of it, or what it's compiled again from.
std::vector<std::byte> without_library(const KeptSnippet& s);

// The board process's side of the agent process, where agents' C++ is compiled and their own systems run: one session per board, one snippet after another.
class AgentProcess {
public:
    // `command` starts it. Every new one takes in `session`, which stays the host's.
    AgentProcess(const SharedWorld& world, std::vector<std::string> command, RestartSettings restart, std::chrono::milliseconds compile_deadline, const SessionState& session, MakerPlaces makers);

    void start();
    void stop();
    // Once a step: takes its answers, ends it when it hangs, and starts another when it has ended.
    void poll();

    // Compiles for a code process that exports these files, going on from the session's compiled code.
    void open(const std::vector<std::string>& exports);
    // The same, but that code counts for nothing: every snippet that is loaded is compiled again, and on_recompiled has them all.
    void recompile(const std::vector<std::string>& exports);
    bool recompiling() const { return recompiling_; }

    // One snippet, once it's known whether the one before started; on_compiled has the answer.
    void compile(CompileRequest what);
    // This snippet's code is another now, or it has no library any more.
    void know(const std::vector<std::byte>& code);
    // Whether something is compiled now, or not known to have started yet.
    bool at_work() const { return starting_ || (asked_ && asked_->what.id) || target_ != 0; }
    // Compiles the live session for another processor without starting it here.
    bool compile_for(uint8_t processor, const std::vector<std::vector<std::byte>>& known, const std::vector<uint32_t>& snippets);
    // Whether the code compiled last has started: only then can later code use its names.
    void started(bool ok);

    // Runs one of the agents' own systems in there, by the name it has there; it starts again with every new agent process.
    AsyncStart run(const std::string& system);

    pid_t pid() const { return process_ ? process_->pid() : 0; }
    // How many compiles it was ever asked for.
    uint64_t compiles() const { return compiles_; }

    std::function<void(CompiledCode)> on_compiled;
    // The snippets are its `users`.
    std::function<void(CompiledCode)> on_recompiled;
    std::function<void(uint8_t, CompiledCode)> on_target_compiled;
    // It ended, and how.
    std::function<void(const std::string&)> on_crash;

private:
    struct Asked {
        CompileRequest what;
        // It ended while it compiled this, which it is asked for once more.
        bool again = false;
    };
    void send_session();
    void cancel_target();
    void ask();
    // The number of the answer that comes next; 0 when none does.
    uint64_t awaited() const;
    void take(CompiledCode answer);
    // It answers nothing any more, though each compile in there has its deadline.
    bool hangs();
    void ended(const std::string& how);

    AgentCopies copies_;
    std::vector<std::string> command_;
    MakerPlace claude_, openai_;
    std::string folder_;
    std::chrono::milliseconds deadline_;
    const SessionState& session_;
    Restarts restarts_;
    std::unique_ptr<ChildProcess> process_;
    std::vector<std::string> exports_;
    std::optional<Asked> asked_;
    // Compiled, and not known to have started yet.
    bool starting_ = false;
    bool running_ = false, recompiling_ = false;
    // Compiles asked for, which number the answers, and the number of the one for all snippets again.
    uint64_t compiles_ = 0, again_ = 0;
    // The compiler's own number for its next compile, from which another agent process goes on.
    uint32_t next_number_ = 1;
    uint8_t target_ = 0;
    // When it was last asked, answered, began a compile, or took in more of what it was sent, and how much of that was left then.
    Clock::time_point went_on_{};
    size_t unsent_ = 0;
};

} // namespace dv::code_process
