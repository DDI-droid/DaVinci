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

namespace dv::agent {

namespace {

// Handed descriptors are first copied above this, so moving one into place never overwrites another.
constexpr int kStagingFd = 64;
constexpr uint64_t kNsPerMs = 1000000;

int open_pidfd(pid_t pid) { return int(syscall(SYS_pidfd_open, pid, 0)); }

std::string exit_text(int status) {
    char buf[128];
    if (WIFSIGNALED(status)) std::snprintf(buf, sizeof(buf), "killed by signal %d (%s)", WTERMSIG(status), strsignal(WTERMSIG(status)));
    else if (WIFEXITED(status)) std::snprintf(buf, sizeof(buf), "exited with status %d", WEXITSTATUS(status));
    else std::snprintf(buf, sizeof(buf), "ended with status %#x", status);
    return buf;
}

} // namespace

// One agent process and the channels to it.
struct Host::Process {
    pid_t pid = 0;
    int pidfd = -1, control = -1;
    std::unique_ptr<Turns> turns;
    FrameReader reader;
    FrameWriter writer;
    Clock::time_point started;
    bool ready = false;
    LoadResult loaded;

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
    if (state_ != AgentState::Stopped) return;
    crashes_in_a_row_ = 0;
    restart_at_ = Clock::now();
    state_ = AgentState::Waiting;
    poll();
}

void Host::stop() {
    now_.reset();
    next_.reset();
    state_ = AgentState::Stopped;
}

std::unique_ptr<Host::Process> Host::spawn() {
    auto p = std::make_unique<Process>();
    std::string error;
    p->turns = Turns::create(settings_.turn_bytes, settings_.wait, &error);
    DV_CHECK(p->turns, "agent: %s", error.c_str());
    int pair[2];
    DV_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "agent: socketpair failed (%s)", std::strerror(errno));

    const int handed[kHandedFds] = {world_.fd(), p->turns->fd(), pair[1]};
    int staged[kHandedFds];
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (int i = 0; i < kHandedFds; ++i) {
        staged[i] = fcntl(handed[i], F_DUPFD_CLOEXEC, kStagingFd);
        DV_CHECK(staged[i] >= 0, "agent: cannot copy a descriptor (%s)", std::strerror(errno));
        posix_spawn_file_actions_adddup2(&actions, staged[i], kFirstFd + i);
    }
    // Nothing else the node has open, such as its iPad listener and links, reaches agent code.
    posix_spawn_file_actions_addclosefrom_np(&actions, kFirstFd + kHandedFds);
    std::vector<std::string> args = {settings_.program, "--world", world_arg(world_.place()), "--parent", std::to_string(getpid())};
    if (!settings_.engine.empty()) args.insert(args.end(), {"--engine", settings_.engine});
    if (settings_.core_dumps) args.push_back("--core-dumps");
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
    DV_CHECK(p->pidfd >= 0, "agent: pidfd_open failed (%s)", std::strerror(errno));
    p->started = Clock::now();
    p->writer.add(uint32_t(Msg::Load), encode(LoadRequest{session_.snippets}));
    p->writer.flush(p->control);
    return p;
}

void Host::read(Process& p, bool& ready, LoadResult& loaded) {
    Frame f;
    while (p.reader.next(f)) {
        if (f.kind == uint32_t(Msg::Ready)) {
            ready = decode(f.body, loaded);
            continue;
        }
        CompileResult r;
        if (f.kind != uint32_t(Msg::Compiled) || !decode(f.body, r) || sent_.empty() || sent_.front().id != r.id) continue;
        if (r.ok) session_.snippets.push_back(std::move(sent_.front().source));
        sent_.pop_front();
        if (r.ok) session_changed();
        if (on_compiled) on_compiled(r);
    }
}

void Host::poll() {
    if (state_ == AgentState::Waiting && Clock::now() >= restart_at_) {
        if (auto p = spawn()) {
            become_running(std::move(p));
        } else {
            restart_at_ = Clock::now() + restart_delay();
            ++crashes_in_a_row_;
        }
    }
    if (now_) {
        bool open = now_->pump();
        bool ready = false;
        read(*now_, ready, now_->loaded);
        if (ready) {
            now_->ready = true;
            state_ = AgentState::Attached;
            if (on_loaded) on_loaded(now_->loaded);
        }
        if (!open || !now_->alive()) ended(false, Waited::Gone);
    }
    if (next_) {
        bool open = next_->pump();
        bool ready = false;
        read(*next_, ready, next_->loaded);
        next_->ready |= ready;
        if (!open || !next_->alive()) successor_ended();
        else if (next_->ready) become_running(std::move(next_));
    }
    // The successor loads the session once every snippet sent before the retire has its answer.
    if (retiring_ && !next_ && sent_.empty() && now_) {
        next_ = spawn();
        if (!next_) retiring_ = false;
    }
}

pid_t Host::pid() const { return now_ ? now_->pid : 0; }

std::span<std::byte> Host::message() { return now_->turns->message(); }

uint32_t Host::answer_kind() const { return now_->turns->answer_kind(); }

std::span<const std::byte> Host::answer() const {
    if (in_parts_) return whole_answer_;
    return now_->turns->answer();
}

bool Host::disabled(uint64_t behavior) const {
    return std::find(session_.disabled.begin(), session_.disabled.end(), behavior) != session_.disabled.end();
}

StatusReport Host::look() {
    StatusReport s{uint8_t(state_), pid(), starts_, session_, {notices_.begin(), notices_.end()}};
    notices_.clear();
    return s;
}

void Host::notice(std::string text) {
    notices_.push_back(std::move(text));
    while (notices_.size() > settings_.notices_kept) notices_.pop_front();
}

void Host::session_changed() {
    if (on_session) on_session(session_);
}

std::string Host::describe(Waited why, int status) const {
    if (why == Waited::Overdue) return "ran past the turn deadline of " + std::to_string(settings_.wait.deadline_ns / kNsPerMs) + " ms and was ended";
    if (why == Waited::Broken) return "broke the turn protocol and was ended";
    return exit_text(status);
}

// A new running process: the one it replaces is killed, and compiles held for it go out.
void Host::become_running(std::unique_ptr<Process> p) {
    now_ = std::move(p);
    retiring_ = false;
    state_ = now_->ready ? AgentState::Attached : AgentState::Starting;
    if (now_->ready && on_loaded) on_loaded(now_->loaded);
    send_held();
}

void Host::send_held() {
    while (!held_.empty() && now_ && !retiring_) {
        send_compile(held_.front());
        held_.pop_front();
    }
}

Waited Host::turn(Process& p, uint32_t kind, size_t bytes) { return p.turns->call(kind, bytes, [&p] { return p.alive(); }); }

Waited Host::call(uint32_t kind, size_t bytes) {
    DV_CHECK(attached(), "agent: a turn needs an attached agent process");
    Process& p = *now_;
    Waited w = turn(p, kind, bytes);
    in_parts_ = w == Waited::Answered && p.turns->answer_continues();
    if (in_parts_) {
        std::span<const std::byte> first = p.turns->answer();
        whole_answer_.assign(first.begin(), first.end());
        while (w == Waited::Answered && p.turns->answer_continues()) {
            w = turn(p, kContinueCall, 0);
            std::span<const std::byte> part = p.turns->answer();
            if (w == Waited::Answered) whole_answer_.insert(whole_answer_.end(), part.begin(), part.end());
        }
    }
    if (w != Waited::Answered) w = ended(true, w);
    return w;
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
}

void Host::retire() {
    if (now_) retiring_ = true;
}

// Snippets in flight when a process dies may have killed it, so they fail rather than go again. True when overdue.
Waited Host::ended(bool in_turn, Waited why) {
    Crash c;
    c.in_turn = in_turn;
    c.running = now_->turns->running();
    Clock::time_point started = now_->started;
    c.status = now_->end();
    // A process that died of its own signal crashed, even if the deadline came while it was still dying.
    if (why == Waited::Overdue && !(WIFSIGNALED(c.status) && WTERMSIG(c.status) == SIGKILL)) why = Waited::Gone;
    c.overdue = why == Waited::Overdue;
    c.what = describe(why, c.status);
    now_.reset();
    for (const Pending& p : sent_)
        if (on_compiled) on_compiled(CompileResult{p.id, false, "the agent process ended before this compiled: " + c.what + "\n"});
    sent_.clear();
    if (Clock::now() - started >= settings_.restart.healthy) crashes_in_a_row_ = 0;
    blame(c);
    if (on_crash) on_crash(c);
    if (next_) {
        become_running(std::move(next_));
        return why;
    }
    restart_at_ = Clock::now() + restart_delay();
    ++crashes_in_a_row_;
    state_ = AgentState::Waiting;
    return why;
}

void Host::successor_ended() {
    Crash c;
    c.successor = true;
    c.running = next_->turns->running();
    c.status = next_->end();
    c.what = exit_text(c.status);
    next_.reset();
    retiring_ = false;
    send_held();
    blame(c);
    if (on_crash) on_crash(c);
}

// Never restart into the same failure: the behavior that was running is disabled, a snippet that crashed loading is dropped.
void Host::blame(const Crash& c) {
    notice("the agent process " + c.what);
    if (c.running & kLoadingSnippet) {
        size_t i = size_t(c.running & ~kLoadingSnippet);
        if (i >= session_.snippets.size()) return;
        notice("snippet " + std::to_string(i + 1) + " left the session: the agent process ended while loading it:\n" + session_.snippets[i]);
        session_.snippets.erase(session_.snippets.begin() + ptrdiff_t(i));
        session_changed();
        return;
    }
    if (!c.running || disabled(c.running)) return;
    session_.disabled.push_back(c.running);
    notice("behavior " + std::to_string(c.running) + " is disabled: the agent process ended while it ran");
    session_changed();
}

std::chrono::milliseconds Host::restart_delay() const {
    if (crashes_in_a_row_ == 0) return std::chrono::milliseconds(0);
    auto d = settings_.restart.again;
    for (uint32_t i = 1; i < crashes_in_a_row_ && d < settings_.restart.most; ++i) d *= 2;
    return std::min(d, settings_.restart.most);
}

} // namespace dv::agent
