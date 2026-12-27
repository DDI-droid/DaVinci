#include "agent/host.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

extern char** environ;

namespace dv::code_process {

namespace {

// Handed descriptors are first copied above this, so moving one into place never overwrites another.
constexpr int kStagingFd = 64;
constexpr uint64_t kNsPerMs = 1000000;

int open_pidfd(pid_t pid) { return int(syscall(SYS_pidfd_open, pid, 0)); }

constexpr size_t kExitTextChars = 128;

std::string exit_text(int status) {
    char buf[kExitTextChars];
    if (WIFSIGNALED(status)) std::snprintf(buf, sizeof(buf), "killed by signal %d (%s)", WTERMSIG(status), strsignal(WTERMSIG(status)));
    else if (WIFEXITED(status)) std::snprintf(buf, sizeof(buf), "exited with status %d", WEXITSTATUS(status));
    else std::snprintf(buf, sizeof(buf), "ended with status %#x", status);
    return buf;
}

} // namespace

// One code process and the channels to it.
struct Host::Process {
    pid_t pid = 0;
    int pidfd = -1, control = -1;
    std::unique_ptr<Turns> turns;
    FrameReader reader;
    FrameWriter writer;
    Clock::time_point started;
    bool ready = false;
    LoadResult loaded;
    // The load marker last seen while it loads, and since when.
    uint64_t load_marker = 0;
    Clock::time_point load_since = Clock::now();
    // The snippets it was told to load, so blame names one by its text, not by an index into a session that moved on.
    std::vector<std::string> loading;
    // A failed snippet left its session unlike any reload; it compiles nothing more and must be replaced.
    bool damaged = false;

    ~Process() {
        if (pid) end();
        if (pidfd >= 0) close(pidfd);
        if (control >= 0) close(control);
    }
    bool alive() const {
        pollfd p{pidfd, POLLIN, 0};
        return ::poll(&p, 1, 0) == 0;
    }
    // Kills it if it still runs and returns how it ended.
    int end() {
        int status = 0;
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        pid = 0;
        return status;
    }
    // Takes its frames; false once it has closed its end or broken the stream.
    bool pump() { return writer.flush(control) && reader.pump(control); }
};

Host::Host(SharedWorld& world, HostSettings settings) : world_(world), settings_(std::move(settings)) {}

Host::~Host() { stop(); }

void Host::start() {
    if (state_ != CodeProcessState::Stopped) return;
    crashes_in_a_row_ = 0;
    restart_at_ = Clock::now();
    state_ = CodeProcessState::Waiting;
    poll();
}

void Host::stop() {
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
    int pair[2];
    DV_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "code process: socketpair failed (%s)", std::strerror(errno));

    const int handed[kHandedFds] = {world_.fd(), p->turns->fd(), pair[1]};
    int staged[kHandedFds];
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (int i = 0; i < kHandedFds; ++i) {
        staged[i] = fcntl(handed[i], F_DUPFD_CLOEXEC, kStagingFd);
        DV_CHECK(staged[i] >= 0, "code process: cannot copy a descriptor (%s)", std::strerror(errno));
        posix_spawn_file_actions_adddup2(&actions, staged[i], kFirstFd + i);
    }
    // Nothing else the node has open, such as its iPad listener and links, reaches agent code.
    posix_spawn_file_actions_addclosefrom_np(&actions, kFirstFd + kHandedFds);
    std::vector<std::string> args = {settings_.program, "--world", world_arg(world_.place()), "--parent", std::to_string(getpid())};
    if (!settings_.engine.empty()) args.insert(args.end(), {"--engine", settings_.engine});
    if (settings_.core_dumps) args.push_back("--core-dumps");
    if (settings_.memory_limit) args.insert(args.end(), {"--memory", std::to_string(settings_.memory_limit)});
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    int rc = posix_spawn(&p->pid, settings_.program.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    for (int fd : staged) close(fd);
    close(pair[1]);
    p->control = pair[0];
    ++starts_;
    if (rc != 0) {
        p->pid = 0;
        Crash c;
        c.what = "cannot start " + settings_.program + ": " + std::strerror(rc);
        notice(c.what);
        if (on_crash) on_crash(c);
        return nullptr;
    }
    p->pidfd = open_pidfd(p->pid);
    DV_CHECK(p->pidfd >= 0, "code process: pidfd_open failed (%s)", std::strerror(errno));
    p->started = Clock::now();
    p->loading = session_.snippets;
    p->writer.add(uint32_t(Msg::Load), encode(LoadRequest{session_.snippets}));
    p->writer.flush(p->control);
    return p;
}

void Host::read(Process& p) {
    Frame f;
    while (p.reader.next(f)) {
        if (f.kind == uint32_t(Msg::Ready)) {
            p.ready = decode(f.body, p.loaded);
            if (p.ready && p.loaded.failed) notice("loading the session, " + std::to_string(p.loaded.failed) + " snippets failed:\n" + p.loaded.diagnostics);
            if (p.ready && &p == now_.get()) attach();
            continue;
        }
        CompileResult r;
        if (f.kind != uint32_t(Msg::Compiled) || !decode(f.body, r) || sent_.empty() || sent_.front().id != r.id) continue;
        if (r.not_compiled) {
            requeue(std::move(sent_.front()));
            sent_.pop_front();
            continue;
        }
        // A fresh process replays what compiled; everything sent after this waits for it.
        if (r.damaged && !p.damaged) {
            notice("a failed snippet damaged the session; a fresh code process is loading it again");
            p.damaged = true;
            retiring_ = true;
        }
        Pending done = std::move(sent_.front());
        sent_.pop_front();
        if (r.ok && r.once) awaiting_once_.push_back({r, r.once});
        if (r.ok) {
            session_.snippets.push_back(std::move(done.source));
            if (!r.registered.empty() && on_registered) on_registered(r.registered, done.agent);
            session_changed();
        }
        if ((!r.ok || !r.once) && on_compiled) on_compiled(r);
    }
}

void Host::wake() {
    if (had_turn_ && attached()) now_->turns->wake();
    had_turn_ = false;
}

void Host::poll() {
    reap();
    answer_ran();
    if (state_ == CodeProcessState::Waiting && Clock::now() >= restart_at_) restart();
    if (now_) pump_running();
    if (next_) pump_successor();
    // The successor loads the session once every snippet sent before the retire has its answer.
    if (retiring_ && !next_ && sent_.empty() && now_) {
        next_ = spawn();
        if (!next_) no_successor();
    }
}

void Host::restart() {
    if (auto p = spawn()) return become_running(std::move(p));
    restart_at_ = Clock::now() + restart_delay();
    ++crashes_in_a_row_;
}

// What it loaded takes effect before what it compiled after that.
void Host::attach() {
    state_ = CodeProcessState::Attached;
    if (on_loaded) on_loaded(now_->loaded);
}

// Its frames; it attaches once loaded, and its end or a compile past the deadline is handled.
void Host::pump_running() {
    bool open = now_->pump();
    read(*now_);
    if (!open || !now_->alive()) ended(false, Ending::Died);
    else if (compile_overdue(*now_)) ended(false, Ending::CompileOverdue);
}

// It takes over once loaded, or is ended if it died or hung while loading.
void Host::pump_successor() {
    bool open = next_->pump();
    read(*next_);
    bool alive = open && next_->alive();
    bool overdue = alive && compile_overdue(*next_);
    if (!alive || overdue) successor_ended(overdue);
    else if (next_->ready) become_running(std::move(next_));
}

// The first snippet still waiting for this once() code; the same text sent twice has the same behaviors.
Host::Awaiting* Host::awaiting(uint64_t behavior) {
    for (Awaiting& a : awaiting_once_)
        for (const SystemEntry& s : a.result.registered.systems)
            if (a.left && s.name.empty() && s.behavior == behavior) return &a;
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

pid_t Host::pid() const { return now_ ? now_->pid : 0; }

// Killed and reaped at once, or left to finish the core dump the node keeps and reaped later: the step never waits.
std::string Host::finish(std::unique_ptr<Process>& p, Faulted faulted, int& status) {
    status = 0;
    if (settings_.core_dumps && faulted != Faulted::None) {
        dying_.push_back(std::move(p));
        return std::string("faulted on its ") + (faulted == Faulted::Compile ? "compile" : "turn") + " thread; its core dump is being written";
    }
    status = p->end();
    p.reset();
    return exit_text(status);
}

void Host::reap() {
    std::erase_if(dying_, [](std::unique_ptr<Process>& p) {
        if (p->alive()) return false;
        waitpid(p->pid, nullptr, WNOHANG);
        p->pid = 0;
        return true;
    });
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
    StatusReport s{uint8_t(state_), pid(), starts_, session_, {}, now_ ? now_->turns->resident() : 0};
    uint64_t& from = seen_notices_[agent];
    for (const Notice& n : notices_)
        if (n.seq >= from) s.notices.push_back(n.text);
    from = next_notice_;
    return s;
}

void Host::notice(std::string text) {
    notices_.push_back(Notice{next_notice_++, std::move(text)});
    while (notices_.size() > settings_.notices_kept) notices_.pop_front();
}

void Host::tell(uint16_t agent, const std::string& text) { notice((agent ? "for agent " + std::to_string(agent) + ": " : "") + text); }

void Host::session_changed() {
    if (on_session) on_session(session_);
}

void Host::keep_observer(uint64_t behavior, uint16_t agent) {
    std::erase_if(session_.observers, [&](const auto& had) { return had.first == behavior; });
    session_.observers.emplace_back(behavior, agent);
}

void Host::keep(std::vector<KeptSystem> systems, std::vector<std::string> gone, std::vector<uint16_t> authors_off) {
    if (session_.systems == systems && session_.gone == gone && session_.authors_off == authors_off) return;
    session_.systems = std::move(systems);
    session_.gone = std::move(gone);
    session_.authors_off = std::move(authors_off);
    session_changed();
}

std::string Host::describe(Ending why, int status) const {
    switch (why) {
    case Ending::TurnOverdue: return "ran past the turn deadline of " + std::to_string(settings_.wait.deadline_ns / kNsPerMs) + " ms and was ended";
    case Ending::Broken: return "broke the turn protocol and was ended";
    case Ending::Oversize: return "answered a turn with more than " + std::to_string(settings_.answer_limit) + " bytes and was ended";
    case Ending::CompileOverdue:
        return "ran past the compile deadline of " + std::to_string(settings_.compile_deadline.count()) + " ms and was ended";
    case Ending::Damaged: return "was ended: a failed snippet damaged its session and no fresh process took over";
    case Ending::Died: break;
    }
    return exit_text(status);
}

// A compile in flight past the deadline, or a new process stuck on one snippet of its load as long.
bool Host::compile_overdue(Process& p) {
    Clock::time_point now = Clock::now();
    if (&p == now_.get() && !sent_.empty() && now - sent_.front().sent_at > settings_.compile_deadline) return true;
    if (p.ready) return false;
    uint64_t marker = p.turns->compiling();
    if (marker != p.load_marker) {
        p.load_marker = marker;
        p.load_since = now;
    }
    return now - p.load_since > settings_.compile_deadline;
}

// A new running process: the one it replaces is killed, and compiles held for it go out.
void Host::become_running(std::unique_ptr<Process> p) {
    now_ = std::move(p);
    retiring_ = false;
    state_ = CodeProcessState::Starting;
    if (now_->ready) attach();
    send_held();
}

// Sent before anything held now, so they go ahead of it, in the order they were sent.
void Host::requeue(Pending p) { held_.insert(held_.begin() + ptrdiff_t(requeued_++), std::move(p)); }

void Host::send_held() {
    while (!held_.empty() && now_ && !retiring_) {
        send_compile(held_.front());
        held_.pop_front();
        if (requeued_) --requeued_;
    }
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
    send_held();
    return id;
}

void Host::send_compile(const Pending& c) {
    now_->writer.add(uint32_t(Msg::Compile), encode(CompileRequest{c.id, c.agent, c.source}));
    now_->writer.flush(now_->control);
    sent_.push_back(c);
    sent_.back().sent_at = Clock::now();
}

void Host::retire() {
    if (now_) retiring_ = true;
}

// The ended process's compiles in flight go again to the next one, except one that is to blame. Returns why it ended.
Waited Host::ended(bool in_turn, Ending why) {
    Crash c;
    c.in_turn = in_turn;
    const std::unique_ptr<Turns> turns = std::move(now_->turns);
    c.compiling = turns->compiling();
    c.faulted = turns->faulted();
    Clock::time_point started = now_->started;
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
    c.compile_overdue = why == Ending::CompileOverdue;
    if (why != Ending::Died) c.what = describe(why, c.status);
    blame(c, loading);
    last_end_ = c.what;
    for (Pending& p : sent_) requeue(std::move(p));
    sent_.clear();
    if (Clock::now() - started >= settings_.restart.healthy) crashes_in_a_row_ = 0;
    if (on_crash) on_crash(c);
    Waited as_turn = why == Ending::TurnOverdue ? Waited::Overdue : c.broken ? Waited::Broken : Waited::Gone;
    if (next_) {
        become_running(std::move(next_));
        return as_turn;
    }
    restart_at_ = Clock::now() + restart_delay();
    ++crashes_in_a_row_;
    state_ = CodeProcessState::Waiting;
    return as_turn;
}

void Host::successor_ended(bool overdue) {
    Crash c;
    c.successor = true;
    c.running = next_->turns->running();
    c.compiling = next_->turns->compiling();
    c.faulted = next_->turns->faulted();
    std::vector<std::string> loading = std::move(next_->loading);
    c.compile_overdue = overdue && c.faulted == Faulted::None;
    c.what = finish(next_, c.faulted, c.status);
    if (c.compile_overdue) c.what = describe(Ending::CompileOverdue, c.status);
    blame(c, loading);
    if (on_crash) on_crash(c);
    no_successor();
}

// Without a successor the running process goes on, unless it is damaged: then it is replaced the way a crashed one is.
void Host::no_successor() {
    retiring_ = false;
    if (now_ && now_->damaged) {
        ended(false, Ending::Damaged);
        return;
    }
    send_held();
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

enum class Culprit : uint8_t { None, Turn, Compile };

Culprit culprit(const Crash& c) {
    if (c.overdue || c.broken) return Culprit::Turn;
    if (c.compile_overdue) return Culprit::Compile;
    if (c.faulted != Faulted::None) return c.faulted == Faulted::Compile ? Culprit::Compile : Culprit::Turn;
    if (!own_fault(c.status)) return Culprit::None;
    if (c.running && !c.compiling) return Culprit::Turn;
    if (c.compiling && !c.running) return Culprit::Compile;
    return Culprit::None;
}

} // namespace

// Never restart into the same failure: the behavior that ran is disabled, a snippet that crashed compiling or loading goes.
void Host::blame(const Crash& c, const std::vector<std::string>& loaded) {
    notice("the code process " + c.what);
    switch (culprit(c)) {
    case Culprit::None: return;
    case Culprit::Turn:
        // What runs once never runs again, so there is nothing to disable.
        if (!c.running || (c.running & kOnceAction) || disabled(c.running)) return;
        session_.disabled.push_back(c.running);
        notice("behavior " + std::to_string(c.running) + " is disabled: the code process ended while it ran");
        session_changed();
        return;
    case Culprit::Compile: break;
    }
    // A compile past its deadline is the oldest one sent, even if the code process never marked it.
    uint64_t marker = c.compiling;
    if (!marker && c.compile_overdue && !sent_.empty()) marker = kCompilingSnippet | sent_.front().id;
    uint64_t which = marker & kMarkerValue;
    if (marker & kCompilingSnippet) return fail_compile(which, "the code process ended while compiling it: " + c.what + "\n");
    if (!(marker & kLoadingSnippet) || which >= loaded.size()) return;
    auto it = std::find(session_.snippets.begin(), session_.snippets.end(), loaded[size_t(which)]);
    if (it == session_.snippets.end()) return;
    notice("a snippet left the session: the code process ended while loading it:\n" + *it);
    session_.snippets.erase(it);
    session_changed();
}

void Host::fail_compile(uint64_t id, const std::string& why) {
    auto it = std::find_if(sent_.begin(), sent_.end(), [&](const Pending& p) { return p.id == id; });
    if (it == sent_.end()) return;
    sent_.erase(it);
    if (on_compiled) on_compiled(CompileResult{id, false, why});
}

std::chrono::milliseconds Host::restart_delay() const {
    if (crashes_in_a_row_ == 0) return std::chrono::milliseconds(0);
    auto d = settings_.restart.again;
    for (uint32_t i = 1; i < crashes_in_a_row_ && d < settings_.restart.most; ++i) d *= 2;
    return std::min(d, settings_.restart.most);
}

} // namespace dv::code_process
