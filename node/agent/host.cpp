#include "agent/host.hpp"

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include "agent/program.hpp"

namespace dv::code_process {

namespace {

constexpr uint64_t kNsPerMs = 1000000;

// What starts `program`, with all that every program the board process starts is told.
std::vector<std::string> command(const std::string& program, const HostSettings& settings) {
    std::vector<std::string> c = {program, "--parent", std::to_string(getpid())};
    if (settings.core_dumps) c.push_back("--core-dumps");
    if (settings.memory_limit) c.insert(c.end(), {"--memory", std::to_string(settings.memory_limit)});
    return c;
}

} // namespace

// One code process and the channels to it.
struct Host::Process {
    std::unique_ptr<ChildProcess> child;
    std::unique_ptr<Turns> turns;
    // Where it finds the session's code; -1 once that is written.
    int code_file = -1;
    // Which build it is, once it said so.
    std::string build;
    bool ready = false;
    LoadResult loaded;
    // The load marker last seen while it loads, and since when.
    uint64_t load_marker = 0;
    Clock::time_point load_since = Clock::now();
    // The snippets it was told to load, so blame names one by its text, not by an index into a session that moved on.
    std::vector<std::string> loading;

    ~Process() {
        if (code_file >= 0) close(code_file);
    }
    bool alive() const { return child->alive(); }
    // It said which build it is, and has no code yet.
    bool waits() const { return !build.empty() && code_file >= 0; }
};

Host::Host(SharedWorld& world, HostSettings settings)
    : world_(world), settings_(std::move(settings)), restarts_(settings_.restart),
      agent_(command(settings_.agent_program, settings_), settings_.restart, settings_.compile_deadline, session_) {
    agent_.on_compiled = [this](CompiledCode code) { compiled(std::move(code)); };
    agent_.on_recompiled = [this](std::vector<CompiledCode> all) { recompiled(std::move(all)); };
    agent_.on_crash = [this](const std::string& how) { notice("the agent process " + how); };
}

Host::~Host() { stop(); }

void Host::start() {
    if (state_ != CodeProcessState::Stopped) return;
    restarts_.reset();
    state_ = CodeProcessState::Waiting;
    agent_.start();
    poll();
}

void Host::stop() {
    agent_.stop();
    now_.reset();
    next_.reset();
    dying_.clear();
    state_ = CodeProcessState::Stopped;
}

std::unique_ptr<Host::Process> Host::spawn() {
    auto p = std::make_unique<Process>();
    std::string error;
    p->turns = Turns::create(settings_.turn_bytes, settings_.wait, &error);
    DV_CHECK(p->turns, "code process: %s", error.c_str());
    p->code_file = memfd_create("davinci-code", MFD_CLOEXEC);
    DV_CHECK(p->code_file >= 0, "code process: no file for its code (%s)", std::strerror(errno));
    std::vector<std::string> c = command(settings_.program, settings_);
    c.insert(c.end(), {"--world", world_arg(world_.place())});
    const int files[] = {world_.fd(), p->turns->fd(), p->code_file};
    ++starts_;
    p->child = ChildProcess::start(std::move(c), files, &error);
    if (p->child) return p;
    Crash crash;
    crash.what = error;
    notice(error);
    if (on_crash) on_crash(crash);
    return nullptr;
}

void Host::read(Process& p) {
    for (Frame f; p.child->next(f);) {
        if (Hello hello; f.kind == uint32_t(Msg::Hello) && p.build.empty() && decode(f.body, hello)) meet(p, hello);
        if (f.kind == uint32_t(Msg::Ready)) {
            p.ready = decode(f.body, p.loaded);
            if (p.ready && !p.loaded.diagnostics.empty()) notice("loading the session, " + std::to_string(p.loaded.failed) + " snippets failed:\n" + p.loaded.diagnostics);
            if (p.ready && &p == now_.get()) attach();
        }
        if (CompileResult r; f.kind == uint32_t(Msg::Compiled) && decode(f.body, r)) started(std::move(r));
    }
}

// Code compiled for its build is loaded; for any other the sources are compiled again first, while the board steps.
void Host::meet(Process& p, const Hello& hello) {
    p.build = hello.build;
    if (p.build == session_.build) {
        agent_.open(hello.exports);
        load(p);
    } else if (!agent_.recompiling()) {
        next_build_ = p.build;
        // The compiler is a new one, so what the last one was asked for goes to it.
        if (under_way_) under_way_->code.reset();
        agent_.recompile(hello.exports);
        if (under_way_) agent_.compile(under_way_->what.source);
    }
}

void Host::load(Process& p) {
    Writer all;
    p.loading.clear();
    for (const KeptSnippet& s : session_.snippets) {
        all.bytes(s.code.data(), s.code.size());
        p.loading.push_back(s.source);
    }
    const bool whole = write(p.code_file, all.buf().data(), all.size()) == ssize_t(all.size());
    DV_CHECK(whole, "code process: the session's code could not be written (%s)", std::strerror(errno));
    close(std::exchange(p.code_file, -1));
    p.load_since = Clock::now();
    p.child->send(Msg::Load, {});
}

// Every snippet has its code for this build, or an author who is told that it doesn't compile any more.
void Host::recompiled(std::vector<CompiledCode> all) {
    for (size_t i = 0; i < all.size(); ++i) {
        KeptSnippet& s = session_.snippets[i];
        s.code = std::move(all[i].code);
        if (!all[i].ok) tell(s.agent, "a snippet no longer compiles, so nothing of it runs:\n" + all[i].diagnostics + "It was:\n" + s.source);
    }
    session_.build = next_build_;
    if (!all.empty()) session_changed(SessionPart::Snippets);
    // The running one has the code from before, so its successor takes over at once.
    if (next_ && now_ && !now_->waits()) become_running(std::move(next_));
    for (Process* p : {now_.get(), next_.get()})
        if (p && p->waits()) load(*p);
}

void Host::wake() {
    if (had_turn_ && attached()) now_->turns->wake();
    had_turn_ = false;
}

void Host::poll() {
    std::erase_if(dying_, [](const std::unique_ptr<Process>& p) { return !p->alive(); });
    answer_ran();
    agent_.poll();
    if (state_ == CodeProcessState::Waiting && restarts_.due()) restart();
    if (now_) pump_running();
    if (next_) pump_successor();
    // The successor loads the session once the snippet under way has its answer.
    if (retiring_ && !next_ && !under_way_ && now_) {
        next_ = spawn();
        retiring_ = next_ != nullptr;
    }
    go_on();
}

void Host::restart() {
    if (auto p = spawn()) return become_running(std::move(p));
    restarts_.ended(Clock::now());
}

void Host::attach() {
    state_ = CodeProcessState::Attached;
    if (on_loaded) on_loaded(now_->loaded);
}

// Its frames; it attaches once loaded, and its end or a snippet that takes too long to start is handled.
void Host::pump_running() {
    bool open = now_->child->pump();
    read(*now_);
    if (!open || !now_->alive()) ended(false, Ending::Died);
    else if (load_overdue(*now_)) ended(false, Ending::LoadOverdue);
}

// It takes over once loaded, or is ended if it died or hung while loading.
void Host::pump_successor() {
    bool open = next_->child->pump();
    read(*next_);
    // It may have taken over already, to load code the running one can't go on from.
    if (!next_) return;
    bool alive = open && next_->alive();
    bool overdue = alive && load_overdue(*next_);
    if (!alive || overdue) successor_ended(overdue);
    else if (next_->ready) become_running(std::move(next_));
}

// The first snippet still waiting for this run-once code; the same text sent twice has the same behaviors.
Host::Awaiting* Host::awaiting(uint64_t behavior) {
    for (Awaiting& a : awaiting_once_)
        for (const SystemEntry& s : a.result.registered.systems)
            if (a.left && s.awaited() && s.behavior == behavior) return &a;
    return nullptr;
}

bool Host::once_ran(uint64_t behavior, const std::string& output) {
    Awaiting* a = awaiting(behavior);
    if (!a) return false;
    a->result.output += output;
    --a->left;
    return true;
}

bool Host::once_failed(uint64_t behavior) {
    Awaiting* a = awaiting(behavior);
    if (!a) return false;
    a->result.ok = false;
    a->result.diagnostics += "compiled, but its run-once code did not finish: the code process " + last_end_ + "\n";
    --a->left;
    return true;
}

// In the step after the last of its once() code ran, so the answer finds what that made as the board shows it.
void Host::answer_ran() {
    std::vector<CompileResult> done;
    std::erase_if(awaiting_once_, [&](Awaiting& a) {
        if (!a.left) done.push_back(std::move(a.result));
        return !a.left;
    });
    for (const CompileResult& r : done)
        if (on_compiled) on_compiled(r);
}

pid_t Host::pid() const { return now_ ? now_->child->pid() : 0; }

// Killed and reaped at once, or left to finish the core dump the node keeps and reaped later: the step never waits.
std::string Host::finish(std::unique_ptr<Process>& p, Faulted faulted, int& status) {
    status = 0;
    if (settings_.core_dumps && faulted != Faulted::None) {
        dying_.push_back(std::move(p));
        return std::string("faulted on its ") + (faulted == Faulted::Load ? "load" : "turn") + " thread; its core dump is being written";
    }
    status = p->child->end();
    p.reset();
    return exit_text(status);
}

std::span<std::byte> Host::message() { return now_->turns->message(); }

uint32_t Host::answer_kind() const { return answered_ ? now_->turns->answer_kind() : kUnknownCall; }

// Nothing after a turn that did not end with an answer: its process may be gone, or another may run.
std::span<const std::byte> Host::answer() const {
    if (!answered_) return {};
    if (in_parts_) return whole_answer_;
    return now_->turns->answer();
}

bool Host::disabled(uint64_t behavior) const {
    return std::find(session_.disabled.begin(), session_.disabled.end(), behavior) != session_.disabled.end();
}

StatusReport Host::look(uint16_t agent) {
    StatusReport s{uint8_t(state_), pid(), starts_, {}, {}, now_ ? now_->turns->resident() : 0};
    for (const KeptSnippet& k : session_.snippets) s.session.snippets.push_back({k.source, k.agent, {}});
    s.session.disabled = session_.disabled;
    uint64_t& from = seen_notices_[agent];
    for (const Notice& n : notices_)
        if (n.seq >= from) s.notices.push_back(n.text);
    from = next_notice_;
    return s;
}

void Host::notice(const std::string& text) { tell(0, text); }

void Host::tell(uint16_t agent, const std::string& text) {
    const std::string_view line(text.data(), text.size() - text.ends_with('\n'));
    notices_.push_back(Notice{next_notice_++, agent, (agent ? "for agent " + std::to_string(agent) + ": " : "") + std::string(line)});
    const auto theirs = [&](const Notice& n) { return n.agent == agent; };
    if (size_t(std::count_if(notices_.begin(), notices_.end(), theirs)) > settings_.notices_kept)
        notices_.erase(std::find_if(notices_.begin(), notices_.end(), theirs));
}

void Host::session_changed(SessionPart part) {
    if (on_session) on_session(session_, part);
}

void Host::keep(std::vector<KeptSystem> systems, std::vector<KeptObserver> observers, std::vector<std::string> gone, std::vector<std::string> gone_observers,
                std::vector<uint16_t> authors_off) {
    if (session_.systems == systems && session_.observers == observers && session_.gone == gone && session_.gone_observers == gone_observers && session_.authors_off == authors_off) return;
    session_.systems = std::move(systems);
    session_.observers = std::move(observers);
    session_.gone = std::move(gone);
    session_.gone_observers = std::move(gone_observers);
    session_.authors_off = std::move(authors_off);
    session_changed(SessionPart::Systems);
}

std::string Host::describe(Ending why, int status) const {
    switch (why) {
    case Ending::TurnOverdue: return "ran past the turn deadline of " + std::to_string(settings_.wait.deadline_ns / kNsPerMs) + " ms and was ended";
    case Ending::Broken: return "broke the turn protocol and was ended";
    case Ending::Oversize: return "answered a turn with more than " + std::to_string(settings_.answer_limit) + " bytes and was ended";
    case Ending::LoadOverdue:
        return "ran past the compile deadline of " + std::to_string(settings_.compile_deadline.count()) + " ms and was ended";
    case Ending::Died: break;
    }
    return exit_text(status);
}

bool Host::load_overdue(Process& p) {
    Clock::time_point now = Clock::now();
    if (p.ready) return &p == now_.get() && under_way_ && under_way_->sent && now - *under_way_->sent > settings_.compile_deadline;
    if (p.waits()) return false;
    uint64_t marker = p.turns->loading();
    if (marker != p.load_marker) {
        p.load_marker = marker;
        p.load_since = now;
    }
    return now - p.load_since > settings_.compile_deadline;
}

// A new running process; the one it replaces is killed.
void Host::become_running(std::unique_ptr<Process> p) {
    now_ = std::move(p);
    retiring_ = false;
    state_ = CodeProcessState::Starting;
    if (now_->ready) attach();
}

Waited Host::turn(Process& p, uint32_t kind, size_t bytes, uint64_t until) {
    return p.turns->call(kind, bytes, [&p] { return p.alive(); }, until);
}

// One deadline for the whole turn, however many parts its answer takes, and a limit on how big it grows.
Waited Host::call(uint32_t kind, size_t bytes) {
    DV_CHECK(attached(), "code process: a turn needs an attached code process");
    Process& p = *now_;
    had_turn_ = true;
    p.turns->set_begun(0);
    answered_ = in_parts_ = false;
    whole_answer_.clear();
    uint64_t until = Turns::clock_ns() + settings_.wait.deadline_ns;
    Waited w = turn(p, kind, bytes, until);
    Ending why = Ending::Died;
    if (w == Waited::Answered && p.turns->answer_continues()) {
        in_parts_ = true;
        std::span<const std::byte> first = p.turns->answer();
        whole_answer_.assign(first.begin(), first.end());
        while (w == Waited::Answered && p.turns->answer_continues()) {
            if (whole_answer_.size() > settings_.answer_limit) {
                why = Ending::Oversize;
                break;
            }
            w = turn(p, kContinueCall, 0, until);
            std::span<const std::byte> part = p.turns->answer();
            if (w == Waited::Answered) whole_answer_.insert(whole_answer_.end(), part.begin(), part.end());
        }
    }
    if (why == Ending::Died && w == Waited::Answered) {
        answered_ = true;
        return w;
    }
    in_parts_ = false;
    whole_answer_.clear();
    if (why == Ending::Died) why = w == Waited::Overdue ? Ending::TurnOverdue : w == Waited::Broken ? Ending::Broken : Ending::Died;
    return ended(true, why);
}

uint64_t Host::compile(std::string source, uint16_t agent) {
    uint64_t id = next_compile_++;
    held_.push_back(Pending{id, std::move(source), agent});
    go_on();
    return id;
}

void Host::go_on() {
    if (!under_way_ && !held_.empty() && !retiring_) {
        under_way_ = UnderWay{std::move(held_.front()), {}, {}};
        held_.pop_front();
        agent_.compile(under_way_->what.source);
    }
    if (!under_way_ || !under_way_->code || under_way_->sent || !attached()) return;
    now_->child->send(Msg::Start, encode(StartRequest{under_way_->what.id, under_way_->code->code}));
    under_way_->sent = Clock::now();
}

void Host::compiled(CompiledCode code) {
    if (code.ok) {
        under_way_->code = std::move(code);
        return;
    }
    // Without a build that counts, the next code process has everything compiled again, and then this snippet.
    if (code.lost) {
        session_.build.clear();
        retire();
        if (!std::exchange(under_way_->what.waited, true)) {
            held_.push_front(std::move(under_way_->what));
            under_way_.reset();
            return;
        }
    }
    failed(code.diagnostics);
}

// The code process's answer for the snippet under way.
void Host::started(CompileResult r) {
    if (!under_way_ || !under_way_->sent || r.id != under_way_->what.id) return;
    if (!r.ok) return failed(under_way_->code->diagnostics + r.diagnostics, r.output);
    UnderWay done = std::move(*under_way_);
    under_way_.reset();
    r.diagnostics = done.code->diagnostics;
    if (r.once) awaiting_once_.push_back({r, r.once});
    session_.snippets.push_back({std::move(done.what.source), done.what.agent, std::move(done.code->code)});
    agent_.started(true);
    if (!r.registered.empty() && on_registered) on_registered(r.registered, done.what.agent);
    session_changed(SessionPart::LastSnippet);
    if (!r.once && on_compiled) on_compiled(r);
}

void Host::failed(const std::string& why, const std::string& output) {
    const uint64_t id = under_way_->what.id;
    if (under_way_->code) agent_.started(false);
    under_way_.reset();
    if (on_compiled) on_compiled(CompileResult{id, false, why, output});
}

void Host::retire() {
    if (now_) retiring_ = true;
}

// The snippet that was starting goes to the next one, unless it is to blame. Returns why it ended.
Waited Host::ended(bool in_turn, Ending why) {
    Crash c;
    c.in_turn = in_turn;
    const std::unique_ptr<Turns> turns = std::move(now_->turns);
    c.loading = turns->loading();
    c.faulted = turns->faulted();
    Clock::time_point started = now_->child->started();
    std::vector<std::string> loading = std::move(now_->loading);
    if (c.faulted != Faulted::None) why = Ending::Died;
    c.what = finish(now_, c.faulted, c.status);
    // A turn past its deadline goes on until the process is killed.
    c.running = turns->running();
    begun_ = turns->begun();
    // A process that died of its own signal crashed, even if a deadline came while it was still dying.
    if (why != Ending::Died && !(WIFSIGNALED(c.status) && WTERMSIG(c.status) == SIGKILL)) why = Ending::Died;
    c.overdue = why == Ending::TurnOverdue;
    c.broken = why == Ending::Broken || why == Ending::Oversize;
    c.load_overdue = why == Ending::LoadOverdue;
    if (why != Ending::Died) c.what = describe(why, c.status);
    blame(c, loading);
    last_end_ = c.what;
    if (under_way_) under_way_->sent.reset();
    if (on_crash) on_crash(c);
    Waited as_turn = why == Ending::TurnOverdue ? Waited::Overdue : c.broken ? Waited::Broken : Waited::Gone;
    if (next_) {
        become_running(std::move(next_));
        return as_turn;
    }
    restarts_.ended(started);
    state_ = CodeProcessState::Waiting;
    return as_turn;
}

void Host::successor_ended(bool overdue) {
    Crash c;
    c.successor = true;
    c.running = next_->turns->running();
    c.loading = next_->turns->loading();
    c.faulted = next_->turns->faulted();
    std::vector<std::string> loading = std::move(next_->loading);
    c.load_overdue = overdue && c.faulted == Faulted::None;
    c.what = finish(next_, c.faulted, c.status);
    if (c.load_overdue) c.what = describe(Ending::LoadOverdue, c.status);
    blame(c, loading);
    retiring_ = false;
    if (on_crash) on_crash(c);
}

namespace {

// Faults code raises on itself; a kill or exit from outside (the OOM killer, an admin) blames nothing.
bool own_fault(int status) {
    if (!WIFSIGNALED(status)) return false;
    switch (WTERMSIG(status)) {
    case SIGSEGV:
    case SIGBUS:
    case SIGILL:
    case SIGFPE:
    case SIGABRT:
    case SIGTRAP:
    case SIGSYS: return true;
    default: return false;
    }
}

enum class Culprit : uint8_t { None, Turn, Load };

Culprit culprit(const Crash& c) {
    if (c.overdue || c.broken) return Culprit::Turn;
    if (c.load_overdue) return Culprit::Load;
    if (c.faulted != Faulted::None) return c.faulted == Faulted::Load ? Culprit::Load : Culprit::Turn;
    if (!own_fault(c.status)) return Culprit::None;
    if (c.running && !c.loading) return Culprit::Turn;
    if (c.loading && !c.running) return Culprit::Load;
    return Culprit::None;
}

} // namespace

// Never restart into the same failure: the behavior that ran is disabled, a snippet that crashed as it started goes.
void Host::blame(const Crash& c, const std::vector<std::string>& loaded) {
    notice("the code process " + c.what);
    switch (culprit(c)) {
    case Culprit::None: return;
    case Culprit::Turn:
        // What runs once never runs again, so there is nothing to disable.
        if (!c.running || (c.running & kOnceAction) || disabled(c.running)) return;
        session_.disabled.push_back(c.running);
        notice("behavior " + std::to_string(c.running) + " is disabled: the code process ended while it ran");
        session_changed(SessionPart::Disabled);
        return;
    case Culprit::Load: break;
    }
    // One past its deadline is to blame even if the code process never marked it.
    const bool starting = under_way_ && under_way_->sent && ((c.loading & kStartingSnippet) || (c.load_overdue && !c.loading));
    if (starting) return failed("the code process ended while compiling it: " + c.what + "\n");
    const uint64_t which = c.loading & kMarkerValue;
    if (!(c.loading & kLoadingSnippet) || which >= loaded.size()) return;
    auto it = std::find_if(session_.snippets.begin(), session_.snippets.end(), [&](const KeptSnippet& s) { return s.source == loaded[size_t(which)]; });
    if (it == session_.snippets.end()) return;
    tell(it->agent, "a snippet left the session: the code process ended while loading it:\n" + it->source);
    session_.snippets.erase(it);
    // The names of all that was compiled after it contain its place, so no code counts any more.
    session_.build.clear();
    session_changed(SessionPart::Snippets);
}

} // namespace dv::code_process
