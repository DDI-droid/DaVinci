#include "agent/agent_process.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <utility>

#include "agent/model.hpp"
#include "davinci/copy.hpp"

namespace dv::code_process {

namespace {

std::span<const std::byte> yes_or_no(bool ok) {
    static constexpr std::byte kNo[1] = {std::byte(0)}, kYes[1] = {std::byte(1)};
    return ok ? kYes : kNo;
}

// In compile deadlines: before a compile it may still have the last snippet to take in.
constexpr int kPatience = 2;

} // namespace

std::vector<std::byte> without_library(const KeptSnippet& s) {
    compiler::Code code;
    if (!compiler::decode(s.code, code)) code = {};
    code.id = s.id;
    code.source = s.source;
    compiler::put_to_rest(code);
    code.processor = compiler::kHostProcessor;
    return compiler::encode(code);
}

MakerPlaces maker_places_from_environment() {
    const auto get = [](const char* name) { const char* value = std::getenv(name); return value ? std::string(value) : std::string(); };
    MakerPlaces makers{{get("DV_CLAUDE_KEY_ENVIRONMENT"), get("DV_CLAUDE_KEY_FILE"), get("DV_CLAUDE_BASE_URL")},
                       {get("DV_OPENAI_KEY_ENVIRONMENT"), get("DV_OPENAI_KEY_FILE"), get("DV_OPENAI_BASE_URL")}};
    ChildProcess::hide_environment(makers.claude.environment);
    ChildProcess::hide_environment(makers.openai.environment);
    return makers;
}

AgentProcess::AgentProcess(const SharedWorld& world, std::vector<std::string> command, RestartSettings restart, std::chrono::milliseconds compile_deadline,
                           const SessionState& session, MakerPlaces makers)
    : copies_(world), command_(std::move(command)), claude_(std::move(makers.claude)), openai_(std::move(makers.openai)),
      deadline_(compile_deadline), session_(session), restarts_(restart) {
    ChildProcess::hide_environment(claude_.environment);
    ChildProcess::hide_environment(openai_.environment);
}

void AgentProcess::start() {
    running_ = true;
    restarts_.reset();
    poll();
}

void AgentProcess::stop() {
    running_ = false;
    process_.reset();
    copies_.ended();
}

void AgentProcess::poll() {
    if (process_) {
        const bool open = process_->pump();
        for (Frame f; process_->next(f);) {
            if (f.kind == uint32_t(Msg::Compiling)) went_on_ = Clock::now();
            if (CompiledCode answer; f.kind == uint32_t(Msg::Code) && decode(f.body, answer)) take(std::move(answer));
        }
        if (!open || !process_->alive()) ended(exit_text(process_->end()));
        else if (hangs()) ended("answered nothing for " + std::to_string(kPatience * deadline_.count()) + " ms and was ended");
    }
    // It first has to be known whether the last code started, so that a new one takes in all that did.
    if (process_ || !running_ || starting_ || !restarts_.due()) return;
    std::string error;
    process_ = ChildProcess::start(command_, copies_.files(), &error);
    if (process_) {
        const auto route = [](const MakerPlace& place) {
            agents::ModelRoute result;
            result.base_url = place.address;
            if (!place.file.empty() && place.environment.empty()) {
                std::ifstream file(place.file, std::ios::binary);
                if (file) std::getline(file, result.key);
                if (!result.key.empty() && result.key.back() == '\r') result.key.pop_back();
            } else if (place.file.empty() && !place.environment.empty()) {
                if (const char* text = std::getenv(place.environment.c_str())) result.key = text;
            }
            return result;
        };
        const agents::ModelRoutes routes{route(claude_), route(openai_)};
        process_->send(Msg::MakerSetup, agents::encode_model_routes(routes));
        return send_session();
    }
    restarts_.ended(Clock::now());
    on_crash(error);
}

AsyncStart AgentProcess::run(const std::string& system) {
    return [this, system](const CopyStart& copy) -> std::unique_ptr<AsyncRun> {
        if (!process_) return nullptr;
        return copies_.run(copy, [&](uint32_t place) { process_->send(Msg::Run, encode(RunRequest{place, system})); });
    };
}

void AgentProcess::open(const std::vector<std::string>& exports) {
    if (exports == exports_) return;
    cancel_target();
    exports_ = exports;
    send_session();
}

void AgentProcess::recompile(const std::vector<std::string>& exports) {
    cancel_target();
    exports_ = exports;
    recompiling_ = true;
    starting_ = false;
    asked_.reset();
    send_session();
    recompiling_ = std::any_of(session_.snippets.begin(), session_.snippets.end(), [](const KeptSnippet& s) { return !s.rests; });
    if (!recompiling_) on_recompiled({});
}

// To a new process, or for a new compiler: what it goes on from, then what it had been asked for.
void AgentProcess::send_session() {
    if (!process_ || exports_.empty()) return;
    process_->send(Msg::Open, encode(OpenRequest{exports_, uint32_t(deadline_.count()), next_number_}));
    AgainRequest again;
    for (const KeptSnippet& s : session_.snippets) {
        process_->send(Msg::Know, recompiling_ || s.code.empty() ? without_library(s) : s.code);
        if (recompiling_ && !s.rests) again.snippets.push_back(s.id);
    }
    compiles_ += again.snippets.size();
    again_ = again.id = compiles_;
    if (!again.snippets.empty()) process_->send(Msg::Again, encode(again));
    went_on_ = Clock::now();
    if (asked_) ask();
}

void AgentProcess::cancel_target() {
    if (!target_) return;
    const uint8_t processor = std::exchange(target_, 0);
    if (on_target_compiled) on_target_compiled(processor, CompiledCode{0, false, "target compilation was interrupted", {}, true});
}

void AgentProcess::ask() {
    asked_->what.id = ++compiles_;
    process_->send(Msg::Compile, encode(asked_->what));
    went_on_ = Clock::now();
}

void AgentProcess::compile(CompileRequest what) {
    asked_ = Asked{std::move(what)};
    if (process_ && !exports_.empty()) ask();
}

bool AgentProcess::compile_for(uint8_t processor, const std::vector<std::vector<std::byte>>& known, const std::vector<uint32_t>& snippets) {
    if (!process_ || exports_.empty() || at_work() || recompiling_ || processor == 0 || processor > 2 || snippets.empty()) return false;
    AgainRequest again;
    again.snippets = snippets;
    target_ = processor;
    process_->send(Msg::Open, encode(OpenRequest{exports_, uint32_t(deadline_.count()), 1, processor, true}));
    for (const auto& code : known) process_->send(Msg::Know, code);
    compiles_ += again.snippets.size();
    again_ = again.id = compiles_;
    process_->send(Msg::Again, encode(again));
    went_on_ = Clock::now();
    return true;
}

void AgentProcess::know(const std::vector<std::byte>& code) {
    if (process_ && !exports_.empty()) process_->send(Msg::Know, code);
}

void AgentProcess::started(bool ok) {
    starting_ = false;
    if (process_) process_->send(Msg::Started, yes_or_no(ok));
}

uint64_t AgentProcess::awaited() const {
    if (recompiling_ || target_) return again_;
    return asked_ ? asked_->what.id : 0;
}

void AgentProcess::take(CompiledCode answer) {
    // What nobody waits for counts for nothing, such as an answer from the compiler before this one.
    if (!answer.id || answer.id != awaited()) return;
    went_on_ = Clock::now();
    if (target_) {
        const uint8_t processor = std::exchange(target_, 0);
        process_->send(Msg::Open, encode(OpenRequest{exports_, uint32_t(deadline_.count()), 1, 0, true}));
        if (on_target_compiled) on_target_compiled(processor, std::move(answer));
        return;
    }
    next_number_ = std::max(next_number_, answer.next_number);
    if (std::exchange(recompiling_, false)) return on_recompiled(std::move(answer));
    asked_.reset();
    starting_ = answer.ok;
    on_compiled(std::move(answer));
}

bool AgentProcess::hangs() {
    const size_t before = std::exchange(unsent_, process_->unsent());
    if (unsent_ != before) went_on_ = Clock::now();
    return awaited() && Clock::now() - went_on_ > kPatience * deadline_;
}

void AgentProcess::ended(const std::string& how) {
    restarts_.ended(process_->started());
    process_.reset();
    copies_.ended();
    on_crash(how);
    if (target_) {
        const uint8_t processor = std::exchange(target_, 0);
        if (on_target_compiled) on_target_compiled(processor, CompiledCode{0, false, "the agent process " + how});
    }
    if (!asked_ || !asked_->what.id || !std::exchange(asked_->again, true)) return;
    asked_.reset();
    on_compiled(CompiledCode{0, false, "the agent process ended while compiling it: " + how + "\n", {}, false});
}

} // namespace dv::code_process
