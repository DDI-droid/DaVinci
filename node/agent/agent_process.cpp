#include "agent/agent_process.hpp"

#include <utility>

namespace dv::code_process {

namespace {

std::span<const std::byte> yes_or_no(bool ok) {
    static constexpr std::byte kNo[1] = {std::byte(0)}, kYes[1] = {std::byte(1)};
    return ok ? kYes : kNo;
}

} // namespace

AgentProcess::AgentProcess(std::vector<std::string> command, RestartSettings restart, std::chrono::milliseconds compile_deadline, const SessionState& session)
    : command_(std::move(command)), deadline_(compile_deadline), session_(session), restarts_(restart) {}

void AgentProcess::start() {
    running_ = true;
    restarts_.reset();
    poll();
}

void AgentProcess::stop() {
    running_ = false;
    process_.reset();
}

void AgentProcess::poll() {
    if (process_) {
        const bool open = process_->pump();
        for (Frame f; process_->next(f);)
            if (CompiledCode answer; f.kind == uint32_t(Msg::Code) && decode(f.body, answer)) take(std::move(answer));
        if (!open || !process_->alive()) ended();
    }
    // It first has to be known whether the last code started, so that a new one takes in all that did.
    if (process_ || !running_ || starting_ || !restarts_.due()) return;
    std::string error;
    process_ = ChildProcess::start(command_, {}, &error);
    if (process_) return send_session();
    restarts_.ended(Clock::now());
    on_crash(error);
}

void AgentProcess::open(const std::vector<std::string>& exports) {
    if (exports == exports_) return;
    exports_ = exports;
    send_session();
}

void AgentProcess::recompile(const std::vector<std::string>& exports) {
    exports_ = exports;
    recompiling_ = true;
    starting_ = false;
    asked_.reset();
    send_session();
    if (session_.snippets.empty()) all_recompiled();
}

// To a new process, or for a new compiler: what it goes on from, then what it had been asked for.
void AgentProcess::send_session() {
    if (!process_ || exports_.empty()) return;
    process_->send(Msg::Open, encode(OpenRequest{exports_, uint32_t(deadline_.count())}));
    recompiled_.clear();
    first_ = compiles_ + 1;
    for (const KeptSnippet& s : session_.snippets) {
        if (recompiling_) {
            ask(s.source);
            process_->send(Msg::Started, yes_or_no(true));
        } else if (!s.code.empty()) {
            process_->send(Msg::Know, s.code);
        }
    }
    if (asked_) asked_->id = ask(asked_->source);
}

uint64_t AgentProcess::ask(const std::string& source) {
    process_->send(Msg::Compile, encode(CompileRequest{++compiles_, 0, source}));
    return compiles_;
}

void AgentProcess::compile(std::string source) {
    asked_ = Asked{std::move(source)};
    if (process_ && !exports_.empty()) asked_->id = ask(asked_->source);
}

void AgentProcess::started(bool ok) {
    starting_ = false;
    if (process_) process_->send(Msg::Started, yes_or_no(ok));
}

void AgentProcess::take(CompiledCode answer) {
    // An answer from the compiler before this one counts for nothing.
    if (answer.id < first_) return;
    if (recompiling_) {
        recompiled_.push_back(std::move(answer));
        if (recompiled_.size() == session_.snippets.size()) all_recompiled();
        return;
    }
    asked_.reset();
    starting_ = answer.ok;
    on_compiled(std::move(answer));
}

void AgentProcess::all_recompiled() {
    recompiling_ = false;
    on_recompiled(std::exchange(recompiled_, {}));
}

void AgentProcess::ended() {
    const std::string how = exit_text(process_->end());
    restarts_.ended(process_->started());
    process_.reset();
    on_crash(how);
    if (!asked_ || !asked_->id || !std::exchange(asked_->again, true)) return;
    asked_.reset();
    on_compiled(CompiledCode{0, false, "the agent process ended while compiling it: " + how + "\n", {}, false});
}

} // namespace dv::code_process
