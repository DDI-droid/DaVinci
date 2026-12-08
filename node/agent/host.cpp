#include "agent/host.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>

#include "agent/protocol.hpp"

extern char** environ;

namespace dv::agent {

namespace {

// Handed descriptors are first copied above this, so moving one into place never overwrites another.
constexpr int kStagingFd = 64;

int open_pidfd(pid_t pid) { return int(syscall(SYS_pidfd_open, pid, 0)); }

std::string describe(int status) {
    char buf[128];
    if (WIFSIGNALED(status)) std::snprintf(buf, sizeof(buf), "killed by signal %d (%s)", WTERMSIG(status), strsignal(WTERMSIG(status)));
    else if (WIFEXITED(status)) std::snprintf(buf, sizeof(buf), "exited with status %d", WEXITSTATUS(status));
    else std::snprintf(buf, sizeof(buf), "ended with status %#x", status);
    return buf;
}

} // namespace

Host::Host(SharedWorld& world, HostSettings settings) : world_(world), settings_(std::move(settings)) {}

Host::~Host() { stop(); }

void Host::start() {
    if (state_ != AgentState::Stopped) return;
    crashes_in_a_row_ = 0;
    spawn();
}

void Host::stop() {
    if (pid_) {
        kill(pid_, SIGKILL);
        waitpid(pid_, nullptr, 0);
        close_process();
    }
    state_ = AgentState::Stopped;
}

void Host::spawn() {
    std::string error;
    turns_ = Turns::create(settings_.turn_bytes, settings_.wait, &error);
    DV_CHECK(turns_, "agent: %s", error.c_str());
    int pair[2];
    DV_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "agent: socketpair failed (%s)", std::strerror(errno));

    const int handed[kHandedFds] = {world_.fd(), turns_->fd(), pair[1]};
    int staged[kHandedFds];
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (int i = 0; i < kHandedFds; ++i) {
        staged[i] = fcntl(handed[i], F_DUPFD_CLOEXEC, kStagingFd);
        DV_CHECK(staged[i] >= 0, "agent: cannot copy a descriptor (%s)", std::strerror(errno));
        posix_spawn_file_actions_adddup2(&actions, staged[i], kFirstFd + i);
    }
    std::vector<std::string> args = {settings_.program, "--world", world_arg(world_.place()), "--parent", std::to_string(getpid())};
    if (!settings_.engine.empty()) args.insert(args.end(), {"--engine", settings_.engine});
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = 0;
    int rc = posix_spawn(&pid, settings_.program.c_str(), &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    for (int fd : staged) close(fd);
    close(pair[1]);
    ++starts_;
    started_at_ = Clock::now();
    if (rc != 0) {
        close(pair[0]);
        turns_.reset();
        state_ = AgentState::Waiting;
        restart_at_ = Clock::now() + restart_delay();
        ++crashes_in_a_row_;
        if (on_crash) on_crash(Crash{0, 0, false, std::string("cannot start ") + settings_.program + ": " + std::strerror(rc)});
        return;
    }
    pid_ = pid;
    pidfd_ = open_pidfd(pid);
    DV_CHECK(pidfd_ >= 0, "agent: pidfd_open failed (%s)", std::strerror(errno));
    control_ = pair[0];
    reader_ = FrameReader();
    writer_ = FrameWriter();
    state_ = AgentState::Starting;
    LoadRequest load;
    if (session) load.sources = session();
    send(uint32_t(Msg::Load), encode(load));
}

bool Host::alive() {
    pollfd p{pidfd_, POLLIN, 0};
    return ::poll(&p, 1, 0) == 0;
}

void Host::poll() {
    if (state_ == AgentState::Waiting && Clock::now() >= restart_at_) spawn();
    if (state_ != AgentState::Starting && state_ != AgentState::Attached) return;
    bool open = writer_.flush(control_) && reader_.pump(control_);
    Frame f;
    while (reader_.next(f)) {
        if (f.kind == uint32_t(Msg::Ready)) state_ = AgentState::Attached;
        if (on_message) on_message(f);
    }
    if (!open || !alive()) ended(false);
}

Waited Host::call(uint32_t kind, size_t bytes) {
    DV_CHECK(attached(), "agent: a turn needs an attached agent process");
    Waited w = turns_->call(kind, bytes, [this] { return alive(); });
    if (w == Waited::Gone) ended(true);
    return w;
}

bool Host::send(uint32_t kind, std::span<const std::byte> body) {
    if (state_ != AgentState::Starting && state_ != AgentState::Attached) return false;
    writer_.add(kind, body);
    writer_.flush(control_);
    return true;
}

void Host::ended(bool in_turn) {
    Crash c;
    c.in_turn = in_turn;
    c.running = turns_->running();
    kill(pid_, SIGKILL);
    waitpid(pid_, &c.status, 0);
    c.what = describe(c.status);
    close_process();
    if (Clock::now() - started_at_ >= settings_.restart.healthy) crashes_in_a_row_ = 0;
    restart_at_ = Clock::now() + restart_delay();
    ++crashes_in_a_row_;
    state_ = AgentState::Waiting;
    if (on_crash) on_crash(c);
}

void Host::close_process() {
    if (pidfd_ >= 0) close(pidfd_);
    if (control_ >= 0) close(control_);
    pidfd_ = control_ = -1;
    pid_ = 0;
    turns_.reset();
}

std::chrono::milliseconds Host::restart_delay() const {
    if (crashes_in_a_row_ == 0) return std::chrono::milliseconds(0);
    auto d = settings_.restart.again;
    for (uint32_t i = 1; i < crashes_in_a_row_ && d < settings_.restart.most; ++i) d *= 2;
    return std::min(d, settings_.restart.most);
}

} // namespace dv::agent
