#include "davinci/process/supervisor.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fstream>
#include <set>

// glibc 2.39's header lacks C linkage.
extern "C" {
#include <sys/pidfd.h>
}

namespace dv::process {

namespace {

constexpr const char* kControllers[] = {"cpu", "memory", "pids"};
constexpr const char* kProcName = "p";
constexpr const char* kDevNull = "/dev/null";
constexpr mode_t kLogMode = 0644;
constexpr int kMaxEpollEvents = 64;
constexpr int kInotifyBuffer = 4096;
constexpr int kSignalPasses = 16;
constexpr int kDefaultWeight = 100;

// What an epoll entry is: the low bits name the source, the rest the process.
constexpr int kTagBits = 2;
constexpr uint64_t kTagInotify = 0, kTagPidfd = 1, kTagTimer = 2, kTagWake = 3;

uint64_t tag(uint64_t process, uint64_t source) { return (process << kTagBits) | source; }

bool epoll_add(int epoll, int fd, uint64_t data) {
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = data;
    return ::epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &ev) == 0;
}

std::string fd_path(int dir_fd, const char* file) {
    return "/proc/self/fd/" + std::to_string(dir_fd) + "/" + file;
}

std::string basename_of(const std::string& path) {
    auto slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string parent_of(const std::string& path) {
    auto slash = path.rfind('/');
    return slash == 0 || slash == std::string::npos ? "/" : path.substr(0, slash);
}

std::string limit_value(uint64_t v) { return v ? std::to_string(v) : "max"; }

// Writes every limit, unlimited ones as "max", so a change can lift a cap again.
std::optional<std::string> apply_limits(const Cgroup& g, const Limits& l) {
    struct Entry {
        const char* file;
        std::string value;
        bool wanted;
    };
    std::string cpu_max = l.cpus > 0
        ? std::to_string(uint64_t(std::llround(l.cpus * double(kCpuPeriodUs)))) + " " + std::to_string(kCpuPeriodUs)
        : "max " + std::to_string(kCpuPeriodUs);
    const Entry entries[] = {
        {"memory.max", limit_value(l.memory_max), l.memory_max != 0},
        {"memory.high", limit_value(l.memory_high), l.memory_high != 0},
        {"cpu.max", cpu_max, l.cpus > 0},
        {"cpu.weight", std::to_string(l.cpu_weight ? l.cpu_weight : kDefaultWeight), l.cpu_weight != 0},
        {"pids.max", limit_value(l.pids_max), l.pids_max != 0},
    };
    for (const auto& e : entries) {
        if (!g.has(e.file)) {
            if (e.wanted) return std::string(e.file) + " is not available: its controller is not delegated";
            continue;
        }
        if (!g.write(e.file, e.value)) return std::string("cannot write ") + e.file + ": " + std::strerror(errno);
    }
    return std::nullopt;
}

bool in_cgroup(pid_t pid, const std::string& path) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/cgroup");
    std::string line;
    if (!std::getline(in, line) || line.rfind("0::", 0) != 0) return false;
    std::string own = line.substr(3);
    return own == path || own.rfind(path + "/", 0) == 0;
}

ExitStatus status_of(const siginfo_t& info) {
    if (info.si_code == CLD_EXITED) return {info.si_status, 0};
    return {0, info.si_status};
}

// Holds the posix_spawn attribute objects for one launch.
struct SpawnSetup {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    SpawnSetup() {
        posix_spawn_file_actions_init(&actions);
        posix_spawnattr_init(&attr);
    }
    ~SpawnSetup() {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
    }
};

} // namespace

struct Supervisor::Proc {
    Handle handle;
    std::string name;
    std::optional<Cgroup> group;
    Fd pidfd;
    pid_t pid = 0;
    Fd timer;
    std::map<std::string, Fd> channels;
    std::vector<int> watches;
    bool outlives_main = false;
    std::chrono::milliseconds grace{0};
    State state = State::Running;
    bool main_reaped = false;
    bool populated = true;
    bool requested = false;
    ExitStatus status;
    uint64_t oom_kills = 0;
};

Supervisor::Supervisor(Cgroup root, Cgroup apps, SupervisorSettings settings)
    : root_(std::move(root)), apps_(std::move(apps)), settings_(std::move(settings)) {}

std::unique_ptr<Supervisor> Supervisor::open(const SupervisorSettings& settings, std::string* error) {
    auto fail = [&](std::string why) -> std::unique_ptr<Supervisor> {
        if (error) *error = std::move(why);
        return nullptr;
    };
    if (!Cgroup::unified()) return fail("cgroup v2 is not mounted at /sys/fs/cgroup");
    std::string path = settings.root;
    if (path.empty()) {
        auto own = Cgroup::own_path();
        if (!own) return fail("cannot read /proc/self/cgroup");
        path = basename_of(*own) == kNodeLeaf ? parent_of(*own) : *own;
    }
    auto root = Cgroup::open(path);
    if (!root) return fail("cannot open cgroup " + path);
    if (::faccessat(root->dir_fd(), "cgroup.subtree_control", W_OK, 0) != 0 ||
        ::faccessat(root->dir_fd(), "cgroup.procs", W_OK, 0) != 0) {
        return fail("cgroup " + path + " is not delegated to this process; run it in a systemd unit with Delegate=yes");
    }
    if (!root->has("cgroup.kill") || !root->has("cgroup.freeze")) {
        return fail("the kernel lacks cgroup.kill or cgroup.freeze (Linux 5.14 or later is needed)");
    }
    auto node = root->child_or_make(kNodeLeaf);
    if (!node) return fail("cannot create " + path + "/" + kNodeLeaf);
    for (auto procs = root->procs(); !procs.empty(); procs = root->procs()) {
        for (pid_t pid : procs) {
            if (!node->move_in(pid) && errno != ESRCH) return fail("cannot move process " + std::to_string(pid) + " into the node's leaf");
        }
    }
    std::vector<std::string> wanted;
    auto available = root->controllers();
    for (const char* c : kControllers) {
        if (std::find(available.begin(), available.end(), c) != available.end()) wanted.emplace_back(c);
    }
    if (!root->enable_for_children(wanted)) return fail("cannot enable controllers in " + path);
    auto apps = root->child_or_make(kAppsGroup);
    if (!apps || !apps->enable_for_children(wanted)) return fail("cannot prepare " + path + "/" + kAppsGroup);

    std::unique_ptr<Supervisor> s(new Supervisor(std::move(*root), std::move(*apps), settings));
    if (!s->init_fds()) return fail(std::string("cannot create the event fds: ") + std::strerror(errno));
    s->kill_leftovers();
    return s;
}

bool Supervisor::init_fds() {
    epoll_.reset(::epoll_create1(EPOLL_CLOEXEC));
    inotify_.reset(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    wake_.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    return epoll_ && inotify_ && wake_ && epoll_add(epoll_.get(), inotify_.get(), tag(0, kTagInotify)) &&
           epoll_add(epoll_.get(), wake_.get(), tag(0, kTagWake));
}

Supervisor::~Supervisor() {
    for (auto& [n, p] : procs_) p->group->kill();
    for (auto& [n, p] : procs_) {
        bool gone = drain(*p->group);
        siginfo_t info{};
        if (gone && p->pidfd) ::waitid(P_PIDFD, p->pidfd.get(), &info, WEXITED);
        release(*p);
    }
}

void Supervisor::kill_leftovers() {
    for (const auto& name : apps_.children()) {
        if (auto g = apps_.child(name)) {
            g->kill();
            drain(*g);
        }
        remove_tree(apps_, name);
        ++leftovers_killed_;
    }
}

bool Supervisor::drain(const Cgroup& group) const {
    Fd in(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (!in || ::inotify_add_watch(in.get(), fd_path(group.dir_fd(), "cgroup.events").c_str(), IN_MODIFY) < 0) return false;
    auto deadline = std::chrono::steady_clock::now() + settings_.drain_wait;
    char buf[kInotifyBuffer];
    while (group.events().populated) {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return false;
        pollfd pfd{in.get(), POLLIN, 0};
        ::poll(&pfd, 1, int(left.count()));
        while (::read(in.get(), buf, sizeof(buf)) > 0) {}
    }
    return true;
}

void Supervisor::remove_tree(const Cgroup& parent, const std::string& name) const {
    if (auto g = parent.child(name)) {
        for (const auto& c : g->children()) remove_tree(*g, c);
    }
    parent.remove_child(name);
}

Supervisor::Proc* Supervisor::find(Handle h) const {
    auto it = procs_.find(h.v);
    return it == procs_.end() ? nullptr : it->second.get();
}

Launched Supervisor::launch(const LaunchSpec& spec) {
    if (auto why = invalid(spec)) return {{}, *why};
    auto p = std::make_unique<Proc>();
    for (;; ++next_) {
        p->name = kProcName + std::to_string(next_);
        p->group = apps_.make_child(p->name);
        if (p->group) break;
        if (errno != EEXIST) return {{}, "cannot create cgroup " + apps_.path() + "/" + p->name + ": " + std::strerror(errno)};
    }
    p->handle = Handle{next_++};
    p->outlives_main = spec.outlives_main;
    p->grace = std::chrono::milliseconds(spec.stop_grace_ms);
    auto fail = [&](std::string why) -> Launched {
        release(*p);
        return {{}, std::move(why)};
    };
    if (auto why = apply_limits(*p->group, spec.limits)) return fail(*why);
    if (!watch(*p)) return fail("cannot watch " + p->group->path());
    if (auto why = spawn(*p, spec)) return fail(*why);
    if (!epoll_add(epoll_.get(), p->pidfd.get(), tag(p->handle.v, kTagPidfd))) return fail("cannot watch the pidfd");
    Handle h = p->handle;
    procs_.emplace(h.v, std::move(p));
    return {h, {}};
}

bool Supervisor::watch(Proc& p) {
    for (const char* file : {"cgroup.events", "memory.events"}) {
        if (!p.group->has(file)) continue;
        int wd = ::inotify_add_watch(inotify_.get(), fd_path(p.group->dir_fd(), file).c_str(), IN_MODIFY);
        if (wd < 0) return false;
        p.watches.push_back(wd);
        watches_[wd] = p.handle.v;
    }
    return !p.watches.empty();
}

std::optional<std::string> Supervisor::spawn(Proc& p, const LaunchSpec& spec) {
    // App ends of the channels first go above every target fd, so placing them never overwrites one another.
    int first_free = kFirstChannelFd + int(spec.channels.size());
    std::vector<Fd> app_ends;
    for (const auto& c : spec.channels) {
        int type = (c.kind == ChannelKind::Stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC;
        int sv[2];
        if (::socketpair(AF_UNIX, type, 0, sv) != 0) return std::string("socketpair: ") + std::strerror(errno);
        p.channels[c.name] = Fd(sv[0]);
        Fd app(sv[1]);
        app_ends.emplace_back(::fcntl(app.get(), F_DUPFD_CLOEXEC, first_free));
        if (!app_ends.back()) return std::string("cannot place a channel: ") + std::strerror(errno);
    }
    Fd log;
    if (!spec.log.empty()) {
        Fd opened(::open(spec.log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, kLogMode));
        if (!opened) return "cannot open the log " + spec.log + ": " + std::strerror(errno);
        log.reset(::fcntl(opened.get(), F_DUPFD_CLOEXEC, first_free));
        if (!log) return std::string("cannot place the log: ") + std::strerror(errno);
    }

    SpawnSetup s;
    if (!spec.cwd.empty()) posix_spawn_file_actions_addchdir_np(&s.actions, spec.cwd.c_str());
    posix_spawn_file_actions_addopen(&s.actions, STDIN_FILENO, kDevNull, O_RDONLY, 0);
    if (log) {
        posix_spawn_file_actions_adddup2(&s.actions, log.get(), STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&s.actions, log.get(), STDERR_FILENO);
    }
    for (size_t i = 0; i < app_ends.size(); ++i) {
        posix_spawn_file_actions_adddup2(&s.actions, app_ends[i].get(), kFirstChannelFd + int(i));
    }
    posix_spawn_file_actions_addclosefrom_np(&s.actions, first_free);

    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    sigdelset(&all, SIGKILL);
    sigdelset(&all, SIGSTOP);
    posix_spawnattr_setsigmask(&s.attr, &none);
    posix_spawnattr_setsigdefault(&s.attr, &all);
    posix_spawnattr_setcgroup_np(&s.attr, p.group->dir_fd());
    posix_spawnattr_setflags(&s.attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSID | POSIX_SPAWN_SETCGROUP);

    auto env = build_environment(spec, current_environment());
    std::vector<char*> argv, envp;
    for (const auto& a : spec.argv) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);

    int pidfd = -1;
    int rc = pidfd_spawnp(&pidfd, argv[0], &s.actions, &s.attr, argv.data(), envp.data());
    if (rc != 0) return "cannot launch " + spec.argv[0] + ": " + std::strerror(rc);
    p.pidfd.reset(pidfd);
    p.pid = pidfd_getpid(pidfd);
    return std::nullopt;
}

bool Supervisor::pause(Handle h) {
    Proc* p = find(h);
    if (!p || (p->state != State::Running && p->state != State::Resuming)) return false;
    if (!p->group->freeze(true)) return false;
    p->state = State::Pausing;
    if (p->group->events().frozen) {
        p->state = State::Paused;
        notify({h, Event::Kind::Paused});
    }
    return true;
}

bool Supervisor::resume(Handle h) {
    Proc* p = find(h);
    if (!p || (p->state != State::Paused && p->state != State::Pausing)) return false;
    if (!p->group->freeze(false)) return false;
    p->state = State::Resuming;
    if (!p->group->events().frozen) {
        p->state = State::Running;
        notify({h, Event::Kind::Resumed});
    }
    return true;
}

bool Supervisor::stop(Handle h) {
    Proc* p = find(h);
    return p && stop(h, p->grace);
}

bool Supervisor::stop(Handle h, std::chrono::milliseconds grace) {
    Proc* p = find(h);
    if (!p) return false;
    p->requested = true;
    if (p->state != State::Stopping) begin_stop(*p, grace);
    return true;
}

bool Supervisor::kill(Handle h) {
    Proc* p = find(h);
    if (!p) return false;
    p->requested = true;
    p->state = State::Stopping;
    return p->group->kill();
}

bool Supervisor::set_limits(Handle h, const Limits& limits) {
    Proc* p = find(h);
    return p && !apply_limits(*p->group, limits);
}

void Supervisor::begin_stop(Proc& p, std::chrono::milliseconds grace) {
    bool was_frozen = p.state == State::Paused || p.state == State::Pausing;
    p.state = State::Stopping;
    // A handler for SIGTERM cannot run while the tree is frozen.
    if (was_frozen) p.group->freeze(false);
    if (grace.count() <= 0) {
        p.group->kill();
        return;
    }
    signal_tree(p, SIGTERM);
    p.timer.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
    itimerspec when{};
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(grace);
    when.it_value.tv_sec = secs.count();
    when.it_value.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(grace - secs).count();
    if (!p.timer || ::timerfd_settime(p.timer.get(), 0, &when, nullptr) != 0 ||
        !epoll_add(epoll_.get(), p.timer.get(), tag(p.handle.v, kTagTimer))) {
        p.group->kill();
    }
}

// Signals by pidfd, after checking the process is still in the tree, so a recycled pid is never hit.
void Supervisor::signal_tree(Proc& p, int sig) {
    std::set<pid_t> done;
    for (int pass = 0; pass < kSignalPasses; ++pass) {
        bool any = false;
        for (pid_t pid : p.group->procs()) {
            if (!done.insert(pid).second) continue;
            any = true;
            Fd fd(::pidfd_open(pid, 0));
            if (!fd || !in_cgroup(pid, p.group->path())) continue;
            if (::pidfd_send_signal(fd.get(), 0, nullptr, 0) == 0) ::pidfd_send_signal(fd.get(), sig, nullptr, 0);
        }
        if (!any) return;
    }
}

void Supervisor::on_grace_over(Proc& p) {
    if (p.populated) p.group->kill();
}

void Supervisor::notify(Event ev) {
    pending_.push_back(ev);
    uint64_t one = 1;
    [[maybe_unused]] ssize_t n = ::write(wake_.get(), &one, sizeof(one));
}

void Supervisor::poll(int timeout_ms, std::vector<Event>& out) {
    epoll_event evs[kMaxEpollEvents];
    int n = ::epoll_wait(epoll_.get(), evs, kMaxEpollEvents, pending_.empty() ? timeout_ms : 0);
    std::vector<uint64_t> changed;
    for (int i = 0; i < n; ++i) {
        uint64_t data = evs[i].data.u64;
        uint64_t source = data & ((1u << kTagBits) - 1);
        Proc* p = find(Handle{data >> kTagBits});
        if (source == kTagInotify) read_inotify(changed);
        else if (source == kTagWake) {
            uint64_t count;
            [[maybe_unused]] ssize_t r = ::read(wake_.get(), &count, sizeof(count));
        } else if (p && source == kTagPidfd) on_pidfd(*p, out);
        else if (p && source == kTagTimer) on_grace_over(*p);
    }
    out.insert(out.end(), pending_.begin(), pending_.end());
    pending_.clear();
    for (uint64_t v : changed) {
        if (Proc* p = find(Handle{v})) on_cgroup_change(*p, out);
    }
    std::vector<uint64_t> done;
    for (auto& [v, p] : procs_) {
        if (ended(*p)) done.push_back(v);
    }
    for (uint64_t v : done) {
        finish(*procs_[v], out);
        procs_.erase(v);
    }
}

void Supervisor::read_inotify(std::vector<uint64_t>& changed) {
    alignas(inotify_event) char buf[kInotifyBuffer];
    for (;;) {
        ssize_t n = ::read(inotify_.get(), buf, sizeof(buf));
        if (n <= 0) return;
        for (char* at = buf; at < buf + n;) {
            auto* ev = reinterpret_cast<inotify_event*>(at);
            if (auto it = watches_.find(ev->wd); it != watches_.end()) {
                if (std::find(changed.begin(), changed.end(), it->second) == changed.end()) changed.push_back(it->second);
                if (ev->mask & IN_IGNORED) watches_.erase(it);
            }
            at += sizeof(inotify_event) + ev->len;
        }
    }
}

void Supervisor::on_pidfd(Proc& p, std::vector<Event>& out) {
    siginfo_t info{};
    if (::waitid(P_PIDFD, p.pidfd.get(), &info, WEXITED | WNOHANG) != 0 || info.si_pid == 0) return;
    ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, p.pidfd.get(), nullptr);
    p.pidfd.reset();
    p.main_reaped = true;
    p.status = status_of(info);
    out.push_back({p.handle, Event::Kind::MainExited, p.status});
    p.populated = p.group->events().populated;
    if (!p.outlives_main && p.populated && p.state != State::Stopping) begin_stop(p, p.grace);
}

void Supervisor::on_cgroup_change(Proc& p, std::vector<Event>& out) {
    auto ev = p.group->events();
    p.populated = ev.populated;
    if (p.state == State::Pausing && ev.frozen) {
        p.state = State::Paused;
        out.push_back({p.handle, Event::Kind::Paused});
    } else if (p.state == State::Resuming && !ev.frozen) {
        p.state = State::Running;
        out.push_back({p.handle, Event::Kind::Resumed});
    }
    uint64_t oom = p.group->keyed("memory.events", "oom_kill").value_or(p.oom_kills);
    if (oom > p.oom_kills) {
        p.oom_kills = oom;
        out.push_back({p.handle, Event::Kind::OutOfMemory, {}, false, oom});
    }
}

bool Supervisor::ended(const Proc& p) const {
    return p.main_reaped && !p.populated;
}

void Supervisor::finish(Proc& p, std::vector<Event>& out) {
    p.state = State::Ended;
    out.push_back({p.handle, Event::Kind::Ended, p.status, p.requested, p.oom_kills});
    release(p);
}

void Supervisor::release(Proc& p) {
    for (int wd : p.watches) {
        ::inotify_rm_watch(inotify_.get(), wd);
        watches_.erase(wd);
    }
    p.watches.clear();
    if (p.pidfd) ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, p.pidfd.get(), nullptr);
    if (p.timer) ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, p.timer.get(), nullptr);
    p.timer.reset();
    p.channels.clear();
    if (p.group) {
        p.group.reset();
        remove_tree(apps_, p.name);
    }
}

State Supervisor::state(Handle h) const {
    const Proc* p = find(h);
    return p ? p->state : State::Ended;
}

std::optional<Usage> Supervisor::usage(Handle h) const {
    const Proc* p = find(h);
    if (!p) return std::nullopt;
    Usage u;
    u.memory = p->group->number("memory.current").value_or(0);
    u.memory_peak = p->group->number("memory.peak").value_or(0);
    u.cpu_us = p->group->keyed("cpu.stat", "usage_usec").value_or(0);
    u.pids = p->group->number("pids.current").value_or(0);
    return u;
}

int Supervisor::channel(Handle h, const std::string& name) const {
    const Proc* p = find(h);
    if (!p) return -1;
    auto it = p->channels.find(name);
    return it == p->channels.end() ? -1 : it->second.get();
}

std::optional<pid_t> Supervisor::main_pid(Handle h) const {
    const Proc* p = find(h);
    if (!p || p->main_reaped) return std::nullopt;
    return p->pid;
}

std::optional<std::string> Supervisor::cgroup_path(Handle h) const {
    const Proc* p = find(h);
    if (!p) return std::nullopt;
    return p->group->path();
}

} // namespace dv::process
