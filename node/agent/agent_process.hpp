#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <sys/types.h>

#include "agent/child_process.hpp"
#include "agent/protocol.hpp"

namespace dv::code_process {

// The board process's side of the agent process, where agents' C++ is compiled: one session per board, one snippet after another.
class AgentProcess {
public:
    // `command` starts it. Every new one takes in `session`, which stays the host's.
    AgentProcess(std::vector<std::string> command, RestartSettings restart, std::chrono::milliseconds compile_deadline, const SessionState& session);

    void start();
    void stop();
    // Once a step: takes its answers, ends it when it hangs, and starts another when it has ended.
    void poll();

    // Compiles for a code process that exports these files, going on from the session's compiled code.
    void open(const std::vector<std::string>& exports);
    // The same, but that code counts for nothing: every source is compiled again, then on_recompiled has an answer for each.
    void recompile(const std::vector<std::string>& exports);
    bool recompiling() const { return recompiling_; }

    // One snippet, once it's known whether the one before started; on_compiled has the answer.
    void compile(std::string source);
    // Whether the code compiled last has started: only then can later code use its names.
    void started(bool ok);

    pid_t pid() const { return process_ ? process_->pid() : 0; }
    // How many compiles it was ever asked for.
    uint64_t compiles() const { return compiles_; }

    std::function<void(CompiledCode)> on_compiled;
    std::function<void(std::vector<CompiledCode>)> on_recompiled;
    // It ended, and how.
    std::function<void(const std::string&)> on_crash;

private:
    struct Asked {
        std::string source;
        uint64_t id = 0;
        // It ended while it compiled this, which it is asked for once more.
        bool again = false;
    };
    void send_session();
    uint64_t ask(const std::string& source);
    // The number of the answer that comes next; 0 when none does.
    uint64_t awaited() const;
    void take(CompiledCode answer);
    void all_recompiled();
    // It answers nothing any more, though each compile in there has its deadline.
    bool hangs();
    void ended(const std::string& how);

    std::vector<std::string> command_;
    std::chrono::milliseconds deadline_;
    const SessionState& session_;
    Restarts restarts_;
    std::unique_ptr<ChildProcess> process_;
    std::vector<std::string> exports_;
    std::optional<Asked> asked_;
    // Compiled, and not known to have started yet.
    bool starting_ = false;
    bool running_ = false, recompiling_ = false;
    std::vector<CompiledCode> recompiled_;
    // Compiles asked for, which number them, and the first one of the compiler that is open now.
    uint64_t compiles_ = 0, first_ = 0;
    // When it was last asked, answered, or took in more of what it was sent, and how much of that was left then.
    Clock::time_point went_on_{};
    size_t unsent_ = 0;
};

} // namespace dv::code_process
