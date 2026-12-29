#include "davinci/process/supervisor.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <set>

#include "davinci/process/launcher.hpp"
#include "davinci/process/start.hpp"

extern char** environ;

namespace dv::process {

namespace {

// The delegated root's fd, closed in a forked child so the lock never outlives the supervisor's process.
std::atomic<int> g_lock_fd{-1};

void close_lock_in_child() {
    int fd = g_lock_fd.load();
    if (fd >= 0) ::close(fd);
}

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr const char* kControllers[] = {"cpu", "memory", "pids"};
constexpr const char* kProcName = "p";
constexpr mode_t kLogMode = 0644;
constexpr int kMaxEpollEvents = 64;
constexpr int kInotifyBuffer = 4096;
constexpr int kSignalPasses = 16;
constexpr int kDefaultWeight = 100;
constexpr size_t kReportMax = 512;
constexpr size_t kAnswerMax = 64;
constexpr milliseconds kInputUpdateFreezeWait{1000};
// waitid's way to name a process by its pidfd, which an older C library's headers don't name.
constexpr idtype_t kByPidfd = idtype_t(3);
// A main process held by a tracer is tried again at this pace instead of on every wakeup.
constexpr milliseconds kReapRetry{50};
constexpr const char* kDelegateYes = "yes\n";

// What an epoll entry is: the low bits name the source, the rest the process.
constexpr int kTagBits = 3;
constexpr uint64_t kTagInotify = 0, kTagPidfd = 1, kTagTimer = 2, kTagWake = 3, kTagReap = 4;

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

std::string errno_text(const std::string& what) { return what + ": " + std::strerror(errno); }

void send_signal(const Fd& pidfd, int sig) { ::syscall(SYS_pidfd_send_signal, pidfd.get(), sig, nullptr, 0); }

int wait_for_exit(const Fd& pidfd, siginfo_t& info, int options = 0) {
    int rc;
    do {
        rc = ::waitid(kByPidfd, id_t(pidfd.get()), &info, WEXITED | options);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

milliseconds left_until(Clock::time_point deadline) {
    return std::max(milliseconds(0), std::chrono::duration_cast<milliseconds>(deadline - Clock::now()));
}

bool owned_by_caller(const Cgroup& g) {
    struct stat st {};
    return ::fstat(g.dir_fd(), &st) == 0 && st.st_uid == ::geteuid();
}

bool ends_with(const std::string& s, const char* suffix) {
    size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// Runs a short command and returns what it printed, or nothing if it failed.
std::optional<std::string> command_output(std::vector<std::string> args) {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) return std::nullopt;
    Fd read_end(fds[0]), write_end(fds[1]);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, write_end.get(), STDOUT_FILENO);
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    int rc = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    write_end.reset();
    if (rc != 0) return std::nullopt;
    std::string out;
    char buf[kAnswerMax];
    for (ssize_t n; (n = ::read(read_end.get(), buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR);) {
        if (n > 0) out.append(buf, size_t(n));
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return std::nullopt;
    return out;
}

// systemd before 256 marks only user@UID.service, so the user manager is asked whether it delegated this unit.
bool delegated_by_own_user_manager(const Cgroup& g) {
    if (::geteuid() == 0 || !owned_by_caller(g)) return false;
    std::string unit = basename_of(g.path());
    if (!ends_with(unit, ".scope") && !ends_with(unit, ".service")) return false;
    std::string manager = "user@" + std::to_string(::geteuid()) + ".service";
    for (std::string p = parent_of(g.path()); p != "/"; p = parent_of(p)) {
        if (basename_of(p) != manager) continue;
        auto m = Cgroup::open(p);
        if (!m || !m->delegated()) return false;
        return command_output({"systemctl", "--user", "show", "--property=Delegate", "--value", unit}) == kDelegateYes;
    }
    return false;
}

std::optional<std::string> root_path(const SupervisorSettings& s) {
    if (!s.root.empty()) return s.root;
    auto own = Cgroup::of();
    if (!own) return std::nullopt;
    // A restarted node is already in its leaf.
    return basename_of(*own) == kNodeLeaf ? parent_of(*own) : *own;
}

std::optional<std::string> take_over(const Cgroup& root, std::optional<Cgroup>& apps) {
    auto node = root.child_or_make(kNodeLeaf);
    if (!node) return errno_text("cannot create " + root.path() + "/" + kNodeLeaf);
    for (auto procs = root.procs(); !procs.empty(); procs = root.procs()) {
        for (pid_t pid : procs) {
            if (!node->move_in(pid) && errno != ESRCH) return errno_text("cannot move process " + std::to_string(pid));
        }
    }
    std::vector<std::string> wanted;
    auto available = root.controllers();
    for (const char* c : kControllers) {
        if (std::find(available.begin(), available.end(), c) != available.end()) wanted.emplace_back(c);
    }
    if (!root.enable_for_children(wanted)) return errno_text("cannot enable controllers in " + root.path());
    apps = root.child_or_make(kAppsGroup);
    if (!apps || !apps->enable_for_children(wanted)) return errno_text("cannot prepare " + root.path() + "/" + kAppsGroup);
    return std::nullopt;
}

std::string limit_value(uint64_t v) { return v ? std::to_string(v) : "max"; }

// Every limit is written, unlimited ones as "max", so a change can lift a cap again.
std::optional<std::string> apply_limits(const Cgroup& g, const Limits& l) {
    if (auto why = invalid(l)) return why;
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
        // With swap left open, memory.max would only push the tree into swap.
        {"memory.swap.max", l.memory_max ? "0" : "max", false},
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
        if (!g.write(e.file, e.value)) return errno_text(std::string("cannot write ") + e.file);
    }
    return std::nullopt;
}

bool in_cgroup(pid_t pid, const std::string& path) {
    auto own = Cgroup::of(pid);
    return own && (*own == path || own->rfind(path + "/", 0) == 0);
}

ExitStatus status_of(const siginfo_t& info) {
    if (info.si_code == CLD_EXITED) return {info.si_status, 0};
    return {0, info.si_status};
}

// Loader variables travel under davinci-launch's prefix; it puts them back just before the app starts.
void stash_loader_variables(std::vector<std::string>& env) {
    size_t n = std::strlen(kLoaderPrefix);
    for (auto& e : env) {
        if (e.compare(0, n, kLoaderPrefix) == 0) e = kLauncherPrefix + e;
    }
}

constexpr const char* kNoDisplay = "cannot start its display, which needs the machine's libEGL.so.1, libGLESv2.so.2 and libgbm.so.1, "
                                   "and its keyboard layouts in /usr/share/X11/xkb";

// davinci-launch writes "ERRNO what" when it cannot start the app; an exec closes the pipe instead.
std::optional<std::string> read_report(int fd, milliseconds wait, bool has_display = false) {
    auto deadline = Clock::now() + wait;
    std::string text;
    char buf[kReportMax];
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        int ready = ::poll(&p, 1, int(left_until(deadline).count()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return has_display ? "its display did not start in time" : "davinci-launch did not start the app in time";
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        text.append(buf, size_t(n));
    }
    if (text == (has_display ? kDisplayUp : "")) return std::nullopt;
    if (text.empty()) return kNoDisplay;
    auto space = text.find(' ');
    int err = std::atoi(text.c_str());
    return text.substr(space == std::string::npos ? 0 : space + 1) + ": " + std::strerror(err);
}

// The program through davinci-launch, inside its compositor when it has a display.
std::vector<std::string> command(const SupervisorSettings& settings, const LaunchSpec& spec, const std::string& report) {
    std::vector<std::string> args{settings.launcher, report};
    if (spec.display != DisplaySize{}) {
        args = {settings.launcher, kIsolateMode, report, settings.compositor, "--size",
                std::to_string(spec.display.width) + "x" + std::to_string(spec.display.height)};
        if (spec.outlives_main) args.push_back("--outlives-app");
        args.insert(args.end(), {"--", settings.launcher, kRunMode, report});
    }
    args.insert(args.end(), spec.argv.begin(), spec.argv.end());
    return args;
}

bool wait_for_frozen(const Cgroup& group, bool frozen) {
    auto deadline = Clock::now() + kInputUpdateFreezeWait;
    do {
        if (group.events().frozen == frozen) return true;
        ::poll(nullptr, 0, 1);
    } while (Clock::now() < deadline);
    return group.events().frozen == frozen;
}

// Holds a running tree still while its input devices change; one that is paused already stays so.
std::optional<std::string> while_frozen(Cgroup& group, const std::function<std::optional<std::string>()>& change) {
    if (group.events().frozen) return change();
    if (!group.freeze(true)) return errno_text("cannot freeze the process tree to change its input devices");
    std::optional<std::string> why;
    if (wait_for_frozen(group, true)) why = change();
    else why = "timed out freezing the process tree to change its input devices";
    if (group.freeze(false) && wait_for_frozen(group, false)) return why;
    return (why ? *why + "; " : "") + "cannot resume the process tree after changing its input devices";
}

} // namespace

struct Supervisor::Proc {
    Handle handle;
    std::string name;
    std::optional<Cgroup> group;
    Fd pidfd;
    pid_t pid = 0;
    Fd timer;
    Fd reap_timer;
    Clock::time_point deadline{};
    struct Plugged {
        std::shared_ptr<UhidDevice> device;
        std::vector<std::string> nodes;
    };
    std::map<std::string, Fd> channels;
    std::vector<Plugged> devices;
    std::vector<int> watches;
    bool leftover = false;
    bool outlives_main = false;
    milliseconds grace{0};
    State state = State::Running;
    bool main_reaped = false;
    bool populated = true;
    bool requested = false;
    bool paused_reported = false;
    ExitStatus status;
    uint64_t oom_kills = 0;
};

Supervisor::Supervisor(Cgroup root, Cgroup apps, SupervisorSettings settings)
    : root_(std::move(root)), apps_(std::move(apps)), settings_(std::move(settings)) {
    if (settings_.launcher.empty()) settings_.launcher = beside_this_program(kLauncherName);
    if (settings_.compositor.empty()) settings_.compositor = beside_this_program(kCompositorName);
}

std::unique_ptr<Supervisor> Supervisor::open(const SupervisorSettings& settings, std::string* error) {
    auto fail = [&](std::string why) -> std::unique_ptr<Supervisor> {
        if (error) *error = std::move(why);
        return nullptr;
    };
    if (!Cgroup::unified()) return fail("cgroup v2 is not mounted at /sys/fs/cgroup");
    auto path = root_path(settings);
    if (!path) return fail("cannot read /proc/self/cgroup");
    auto root = Cgroup::open(*path);
    if (!root) return fail("cannot open cgroup " + *path);
    if (!root->delegated() && !delegated_by_own_user_manager(*root)) {
        return fail("cgroup " + *path + " is not delegated to this process; run it in a systemd unit with Delegate=yes");
    }
    if (!root->has("cgroup.kill") || !root->has("cgroup.freeze")) {
        return fail("the kernel lacks cgroup.kill or cgroup.freeze (Linux 5.14 or later is needed)");
    }
    if (!root->lock()) return fail("another supervisor already manages cgroup " + *path);
    static std::once_flag at_fork;
    std::call_once(at_fork, [] { ::pthread_atfork(nullptr, nullptr, close_lock_in_child); });
    g_lock_fd = root->dir_fd();
    std::optional<Cgroup> apps;
    if (auto why = take_over(*root, apps)) return fail(*why);
    // A write to a channel whose app has gone must not kill the node.
    ::signal(SIGPIPE, SIG_IGN);

    std::unique_ptr<Supervisor> s(new Supervisor(std::move(*root), std::move(*apps), settings));
    if (!s->init_fds()) return fail(errno_text("cannot create the event fds"));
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
    for (auto& [v, p] : procs_) kill_all(*p);
    drain_all();
    for (auto& [v, p] : procs_) {
        siginfo_t info{};
        if (p->pidfd) wait_for_exit(p->pidfd, info, WNOHANG);
        release(*p);
    }
    g_lock_fd = -1;
}

// Every process of the tree by its cgroup, and the main process by its pidfd wherever it went.
bool Supervisor::kill_all(Proc& p) {
    if (p.pidfd) send_signal(p.pidfd, SIGKILL);
    return p.group->kill();
}

// One wait for every tree and main process together, bounded by drain_wait in all.
void Supervisor::drain_all() {
    auto deadline = Clock::now() + settings_.drain_wait;
    char buf[kInotifyBuffer];
    for (;;) {
        std::vector<pollfd> fds{{inotify_.get(), POLLIN, 0}};
        for (auto& [v, p] : procs_) {
            p->populated = p->group->events().populated;
            if (p->populated) continue;
            pollfd main{p->pidfd.get(), POLLIN, 0};
            if (p->pidfd && ::poll(&main, 1, 0) == 0) fds.push_back(main);
        }
        bool any = fds.size() > 1 || std::any_of(procs_.begin(), procs_.end(), [](auto& e) { return e.second->populated; });
        auto left = left_until(deadline);
        if (!any || left.count() == 0) return;
        ::poll(fds.data(), nfds_t(fds.size()), int(left.count()));
        while (::read(inotify_.get(), buf, sizeof(buf)) > 0) {}
    }
}

// Killed now; poll() removes their cgroups once they are empty, so open() never waits.
void Supervisor::kill_leftovers() {
    for (const auto& name : apps_.children()) {
        auto p = std::make_unique<Proc>();
        p->handle = Handle{next_++};
        p->name = name;
        p->group = apps_.child(name);
        p->leftover = true;
        p->main_reaped = true;
        p->requested = true;
        p->state = State::Stopping;
        if (!p->group) continue;
        p->group->kill();
        watch(*p);
        p->populated = p->group->events().populated;
        procs_.emplace(p->handle.v, std::move(p));
        ++leftovers_killed_;
    }
}

void Supervisor::remove_tree(const Cgroup& parent, const std::string& name) const {
    if (auto g = parent.child(name)) {
        for (const auto& c : g->children()) remove_tree(*g, c);
    }
    parent.remove_child(name);
}

Supervisor::Proc* Supervisor::find(Handle h) const {
    auto it = procs_.find(h.v);
    return it == procs_.end() || it->second->leftover ? nullptr : it->second.get();
}

size_t Supervisor::live() const {
    return size_t(std::count_if(procs_.begin(), procs_.end(), [](const auto& e) { return !e.second->leftover; }));
}

std::unique_ptr<Supervisor::Proc> Supervisor::new_proc(std::string& error) {
    auto p = std::make_unique<Proc>();
    for (;; ++next_) {
        p->name = kProcName + std::to_string(next_);
        p->group = apps_.make_child(p->name);
        if (p->group) break;
        if (errno != EEXIST) {
            error = errno_text("cannot create cgroup " + apps_.path() + "/" + p->name);
            return nullptr;
        }
    }
    p->handle = Handle{next_++};
    return p;
}

Launched Supervisor::launch(const LaunchSpec& spec, const std::vector<std::shared_ptr<UhidDevice>>& devices) {
    if (auto why = invalid(spec)) return {{}, *why};
    std::string error;
    auto p = new_proc(error);
    if (!p) return {{}, error};
    p->outlives_main = spec.outlives_main;
    p->grace = milliseconds(spec.stop_grace_ms);
    auto fail = [&](std::string why) -> Launched {
        release(*p);
        return {{}, std::move(why)};
    };
    if (auto why = apply_limits(*p->group, spec.limits)) return fail(*why);
    if (!watch(*p)) return fail("cannot watch " + p->group->path());
    // Its devices have usable nodes before the app starts, so it finds them as it would plugged-in ones.
    for (const auto& device : devices) {
        if (auto why = ready(*p, device)) return fail(*why);
    }
    if (auto why = spawn(*p, spec)) return fail(*why);
    Handle h = p->handle;
    bool watched = epoll_add(epoll_.get(), p->pidfd.get(), tag(h.v, kTagPidfd));
    Proc& kept = *p;
    procs_.emplace(h.v, std::move(p));
    if (!watched) {
        std::string why = errno_text("cannot watch the pidfd");
        abandon(kept);
        return {{}, why};
    }
    return {h, {}};
}

std::optional<std::string> Supervisor::ready(Proc& p, const std::shared_ptr<UhidDevice>& device) {
    auto nodes = device->wait_for_nodes(kDeviceReadyTimeout);
    if (nodes.empty()) return "input device " + device->unique() + " got no node its tree may open (the node's user needs a udev rule for its input devices)";
    p.devices.push_back({device, std::move(nodes)});
    return std::nullopt;
}

// Why the tree's input devices can't change now, or nothing.
std::optional<std::string> Supervisor::refuses_devices(const Proc* p) const {
    if (!p || !p->pidfd || p->main_reaped || p->state == State::Stopping || p->state == State::Ended) return "the process tree has no running main process";
    if (p->state == State::Pausing || p->state == State::Resuming) return "the process tree is changing pause state";
    return std::nullopt;
}

std::optional<std::string> Supervisor::plug(Handle h, const std::shared_ptr<UhidDevice>& device) {
    Proc* p = find(h);
    if (auto why = refuses_devices(p)) return why;
    if (auto why = ready(*p, device)) return why;
    auto why = while_frozen(*p->group, [&] { return update_input_devices(*p, true, p->devices.back().nodes); });
    if (why) p->devices.pop_back();
    return why;
}

std::optional<std::string> Supervisor::unplug(Handle h, const UhidDevice& device) {
    Proc* p = find(h);
    if (auto why = refuses_devices(p)) return why;
    const auto at = std::find_if(p->devices.begin(), p->devices.end(), [&](const auto& d) { return d.device.get() == &device; });
    if (at == p->devices.end()) return "the process tree has no such input device";
    auto why = while_frozen(*p->group, [&] { return update_input_devices(*p, false, at->nodes); });
    p->devices.erase(at);
    return why;
}

std::optional<std::string> Supervisor::update_input_devices(Proc& p, bool add, const std::vector<std::string>& nodes) {
    if (!p.pidfd || p.main_reaped) return "the process tree has no live pidfd";
    int pipe_fds[2];
    if (::pipe2(pipe_fds, O_CLOEXEC) != 0) return errno_text("pipe");
    Fd report_read(pipe_fds[0]), report_write_low(pipe_fds[1]);
    Fd tree_fd(::fcntl(p.pidfd.get(), F_DUPFD_CLOEXEC, kInputDeviceHelperArgs));
    if (!tree_fd) return errno_text("cannot duplicate the tree pidfd");
    Fd report_write(::fcntl(report_write_low.get(), F_DUPFD_CLOEXEC, kInputDeviceHelperArgs));
    if (!report_write) return errno_text("cannot place the input-helper report pipe");

    Start child;
    child.args = {settings_.launcher, kInputDeviceHelperMode, std::to_string(kInputDeviceHelperReport), std::to_string(kInputDeviceHelperPidfd),
                  add ? "add" : "remove"};
    child.args.insert(child.args.end(), nodes.begin(), nodes.end());
    child.env = current_environment();
    child.fds = {{tree_fd.get(), kInputDeviceHelperPidfd}};
    child.report = report_write.get();
    child.report_as = kInputDeviceHelperReport;
    const Started helper = start(child);
    if (!helper.pidfd) return errno_text("cannot start " + settings_.launcher);
    report_write.reset();
    report_write_low.reset();
    tree_fd.reset();
    auto why = read_report(report_read.get(), settings_.launch_wait);
    if (why) send_signal(helper.pidfd, SIGKILL);
    siginfo_t info{};
    if (wait_for_exit(helper.pidfd, info) != 0 && !why) return errno_text("cannot wait for the input-device helper");
    if (!why && (info.si_code != CLD_EXITED || info.si_status != 0)) return "davinci-launch input-device helper failed";
    return why;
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
    // The fds the app gets are first placed above every target number, so no dup2 overwrites another.
    int report_fd = kFirstChannelFd + int(spec.channels.size());
    int high = report_fd + 1;
    std::vector<Fd> app_ends;
    Start child;
    for (const auto& c : spec.channels) {
        int type = (c.kind == ChannelKind::Stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC;
        int sv[2];
        if (::socketpair(AF_UNIX, type, 0, sv) != 0) return errno_text("socketpair");
        Fd node(sv[0]), app(sv[1]);
        if (::fcntl(node.get(), F_SETFL, O_NONBLOCK) != 0) return errno_text("cannot make a channel non-blocking");
        p.channels[c.name] = std::move(node);
        app_ends.emplace_back(::fcntl(app.get(), F_DUPFD_CLOEXEC, high));
        if (!app_ends.back()) return errno_text("cannot place a channel");
        child.fds.push_back({app_ends.back().get(), kFirstChannelFd + int(app_ends.size()) - 1});
    }
    Fd log;
    if (!spec.log.empty()) {
        Fd opened(::open(spec.log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, kLogMode));
        if (!opened) return errno_text("cannot open the log " + spec.log);
        log.reset(::fcntl(opened.get(), F_DUPFD_CLOEXEC, high));
        if (!log) return errno_text("cannot place the log");
        child.fds.push_back({log.get(), STDOUT_FILENO});
        child.fds.push_back({log.get(), STDERR_FILENO});
    }
    int pipe_fds[2];
    if (::pipe2(pipe_fds, O_CLOEXEC) != 0) return errno_text("pipe");
    Fd report_read(pipe_fds[0]), report_write_low(pipe_fds[1]);
    Fd report_write(::fcntl(report_write_low.get(), F_DUPFD_CLOEXEC, high));
    report_write_low.reset();
    if (!report_write) return errno_text("cannot place the report pipe");

    child.env = build_environment(spec, current_environment());
    stash_loader_variables(child.env);
    std::string nodes;
    for (const auto& plugged : p.devices) {
        for (const auto& node : plugged.nodes) nodes += node + "\n";
    }
    child.env.push_back(std::string(kDevicesVar) + "=" + nodes);
    child.args = command(settings_, spec, std::to_string(report_fd));
    child.cwd = spec.cwd;
    child.report = report_write.get();
    child.report_as = report_fd;
    child.cgroup = p.group->dir_fd();

    Started started = start(child);
    if (!started.pidfd) return errno_text("cannot start " + settings_.launcher);
    p.pidfd = std::move(started.pidfd);
    p.pid = started.pid;
    report_write.reset();
    const bool has_display = spec.display != DisplaySize{};
    auto why = read_report(report_read.get(), has_display ? settings_.display_wait : settings_.launch_wait, has_display);
    if (why) {
        // davinci-launch exits right after reporting; one that never answered is killed.
        p.group->kill();
        siginfo_t info{};
        wait_for_exit(p.pidfd, info);
        p.pidfd.reset();
    }
    return why;
}

// After a launch that cannot be watched: killed and reaped now, its cgroup removed by poll() once empty.
void Supervisor::abandon(Proc& p) {
    kill_all(p);
    siginfo_t info{};
    wait_for_exit(p.pidfd, info);
    p.pidfd.reset();
    p.main_reaped = true;
    p.leftover = true;
    p.requested = true;
    p.state = State::Stopping;
    p.channels.clear();
}

bool Supervisor::pause(Handle h) {
    Proc* p = find(h);
    if (!p || (p->state != State::Running && p->state != State::Resuming)) return false;
    if (!p->group->freeze(true)) return false;
    p->state = State::Pausing;
    if (p->group->events().frozen) {
        p->state = State::Paused;
        if (!p->paused_reported) notify({h, Event::Kind::Paused});
        p->paused_reported = true;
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
        if (p->paused_reported) notify({h, Event::Kind::Resumed});
        p->paused_reported = false;
    }
    return true;
}

bool Supervisor::stop(Handle h) {
    Proc* p = find(h);
    return p && stop(h, p->grace);
}

bool Supervisor::stop(Handle h, milliseconds grace) {
    Proc* p = find(h);
    if (!p) return false;
    p->requested = true;
    if (p->state != State::Stopping) begin_stop(*p, grace);
    else if (grace.count() <= 0) kill_all(*p);
    else if (!p->timer || Clock::now() + grace < p->deadline) arm_grace(*p, grace);
    return true;
}

void Supervisor::stop_all() {
    Clock::time_point last{};
    for (const auto& [v, p] : procs_) {
        if (p->leftover) continue;
        stop(p->handle);
        last = std::max(last, p->deadline);
    }
    if (const auto left = std::chrono::ceil<std::chrono::seconds>(left_until(last)); left.count() > 0)
        std::fprintf(stderr, "waiting at most %lld s for %zu program%s to end\n", (long long)left.count(), live(), live() == 1 ? "" : "s");
    std::vector<Event> events;
    while (live() && left_until(last).count() > 0) poll(int(left_until(last).count()), events);
}

bool Supervisor::kill(Handle h) {
    Proc* p = find(h);
    if (!p || !kill_all(*p)) return false;
    p->requested = true;
    p->state = State::Stopping;
    return true;
}

std::optional<std::string> Supervisor::set_limits(Handle h, const Limits& limits) {
    Proc* p = find(h);
    if (!p) return "no such process tree";
    return apply_limits(*p->group, limits);
}

void Supervisor::begin_stop(Proc& p, milliseconds grace) {
    bool was_frozen = p.state == State::Paused || p.state == State::Pausing || p.group->events().frozen;
    p.state = State::Stopping;
    // A handler for SIGTERM cannot run while the tree is frozen.
    if (was_frozen) p.group->freeze(false);
    if (grace.count() <= 0) {
        kill_all(p);
        return;
    }
    signal_tree(p, SIGTERM);
    if (!arm_grace(p, grace)) kill_all(p);
}

bool Supervisor::arm_grace(Proc& p, milliseconds grace) {
    if (!p.timer) {
        p.timer.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        if (!p.timer || !epoll_add(epoll_.get(), p.timer.get(), tag(p.handle.v, kTagTimer))) return false;
    }
    p.deadline = Clock::now() + grace;
    itimerspec when{};
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(grace);
    when.it_value.tv_sec = secs.count();
    when.it_value.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(grace - secs).count();
    return ::timerfd_settime(p.timer.get(), 0, &when, nullptr) == 0;
}

// Signals by pidfd after checking the process is in the tree, then wakes it with SIGCONT, as systemd does.
void Supervisor::signal_tree(Proc& p, int sig) {
    // The main process is reached by its pidfd even if it left the tree.
    if (p.pidfd && !in_cgroup(p.pid, p.group->path())) {
        send_signal(p.pidfd, sig);
        send_signal(p.pidfd, SIGCONT);
    }
    std::set<pid_t> done;
    for (int pass = 0; pass < kSignalPasses; ++pass) {
        bool any = false;
        for (pid_t pid : p.group->procs_below()) {
            if (!done.insert(pid).second) continue;
            any = true;
            Fd fd(int(::syscall(SYS_pidfd_open, pid, 0)));
            if (!fd || !in_cgroup(pid, p.group->path())) continue;
            send_signal(fd, sig);
            send_signal(fd, SIGCONT);
        }
        if (!any) return;
    }
}

void Supervisor::on_grace_over(Proc& p) {
    uint64_t expirations;
    [[maybe_unused]] ssize_t n = ::read(p.timer.get(), &expirations, sizeof(expirations));
    if (p.populated || p.pidfd) kill_all(p);
}

// A tracer holds the main's zombie: its pidfd stays readable, so it is muted and tried again later.
void Supervisor::retry_reap_later(Proc& p) {
    epoll_event ev{};
    ev.data.u64 = tag(p.handle.v, kTagPidfd);
    ::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, p.pidfd.get(), &ev);
    if (!p.reap_timer) {
        p.reap_timer.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
        if (!p.reap_timer || !epoll_add(epoll_.get(), p.reap_timer.get(), tag(p.handle.v, kTagReap))) return;
    }
    itimerspec when{};
    when.it_value.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(kReapRetry).count();
    ::timerfd_settime(p.reap_timer.get(), 0, &when, nullptr);
}

void Supervisor::on_reap_retry(Proc& p, std::vector<Event>& out) {
    uint64_t expirations;
    [[maybe_unused]] ssize_t n = ::read(p.reap_timer.get(), &expirations, sizeof(expirations));
    if (p.pidfd) on_pidfd(p, out);
}

void Supervisor::notify(Event ev) {
    pending_.push_back(ev);
    uint64_t one = 1;
    [[maybe_unused]] ssize_t n = ::write(wake_.get(), &one, sizeof(one));
}

void Supervisor::poll(int timeout_ms, std::vector<Event>& out) {
    // Events from pause() and resume() happened first.
    bool had_pending = !pending_.empty();
    out.insert(out.end(), pending_.begin(), pending_.end());
    pending_.clear();
    epoll_event evs[kMaxEpollEvents];
    int n = ::epoll_wait(epoll_.get(), evs, kMaxEpollEvents, had_pending ? 0 : timeout_ms);
    std::vector<uint64_t> changed;
    for (int i = 0; i < n; ++i) {
        uint64_t data = evs[i].data.u64;
        uint64_t source = data & ((uint64_t(1) << kTagBits) - 1);
        auto it = procs_.find(data >> kTagBits);
        Proc* p = it == procs_.end() ? nullptr : it->second.get();
        if (source == kTagInotify) read_inotify(changed);
        else if (source == kTagWake) {
            uint64_t count;
            [[maybe_unused]] ssize_t r = ::read(wake_.get(), &count, sizeof(count));
        } else if (p && source == kTagPidfd) on_pidfd(*p, out);
        else if (p && source == kTagTimer) on_grace_over(*p);
        else if (p && source == kTagReap) on_reap_retry(*p, out);
    }
    for (uint64_t v : changed) {
        if (auto it = procs_.find(v); it != procs_.end()) on_cgroup_change(*it->second, out);
    }
    std::vector<uint64_t> done;
    for (auto& [v, p] : procs_) {
        if (p->main_reaped && !p->populated) done.push_back(v);
    }
    for (uint64_t v : done) {
        finish(*procs_[v], out);
        procs_.erase(v);
    }
}

void Supervisor::read_inotify(std::vector<uint64_t>& changed) {
    alignas(inotify_event) char buf[kInotifyBuffer];
    auto mark = [&](uint64_t v) {
        if (std::find(changed.begin(), changed.end(), v) == changed.end()) changed.push_back(v);
    };
    for (;;) {
        ssize_t n = ::read(inotify_.get(), buf, sizeof(buf));
        if (n <= 0) return;
        for (char* at = buf; at < buf + n;) {
            auto* ev = reinterpret_cast<inotify_event*>(at);
            at += sizeof(inotify_event) + ev->len;
            // A full queue drops events, so every tree is read again.
            if (ev->mask & IN_Q_OVERFLOW) {
                for (auto& [v, p] : procs_) mark(v);
                continue;
            }
            auto it = watches_.find(ev->wd);
            if (it == watches_.end()) continue;
            mark(it->second);
            if (ev->mask & IN_IGNORED) watches_.erase(it);
        }
    }
}

void Supervisor::on_pidfd(Proc& p, std::vector<Event>& out) {
    siginfo_t info{};
    int rc = wait_for_exit(p.pidfd, info, WNOHANG);
    if (rc != 0 && errno != ECHILD) return;
    if (rc == 0 && info.si_pid == 0) {
        retry_reap_later(p);
        return;
    }
    // ECHILD: something else in the node reaped it, or SIGCHLD is ignored.
    p.status = rc == 0 ? status_of(info) : ExitStatus{0, 0, true};
    ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, p.pidfd.get(), nullptr);
    p.pidfd.reset();
    p.main_reaped = true;
    p.populated = p.group->events().populated;
    if (p.leftover) return;
    out.push_back({p.handle, Event::Kind::MainExited, p.status});
    if (!p.outlives_main && p.populated && p.state != State::Stopping) begin_stop(p, p.grace);
}

void Supervisor::on_cgroup_change(Proc& p, std::vector<Event>& out) {
    auto ev = p.group->events();
    p.populated = ev.populated;
    if (p.leftover) return;
    if (p.state == State::Pausing && ev.frozen) {
        p.state = State::Paused;
        if (!p.paused_reported) out.push_back({p.handle, Event::Kind::Paused});
        p.paused_reported = true;
    } else if (p.state == State::Resuming && !ev.frozen) {
        p.state = State::Running;
        if (p.paused_reported) out.push_back({p.handle, Event::Kind::Resumed});
        p.paused_reported = false;
    }
    check_oom(p, out);
}

void Supervisor::check_oom(Proc& p, std::vector<Event>& out) {
    uint64_t oom = p.group->keyed("memory.events", "oom_kill").value_or(p.oom_kills);
    if (oom <= p.oom_kills) return;
    p.oom_kills = oom;
    out.push_back({p.handle, Event::Kind::OutOfMemory, {}, false, oom});
}

void Supervisor::finish(Proc& p, std::vector<Event>& out) {
    p.state = State::Ended;
    if (!p.leftover) {
        // The kill may end the tree before memory.events reports it.
        check_oom(p, out);
        out.push_back({p.handle, Event::Kind::Ended, p.status, p.requested, p.oom_kills});
    }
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
    if (p.reap_timer) ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, p.reap_timer.get(), nullptr);
    p.timer.reset();
    p.reap_timer.reset();
    p.channels.clear();
    p.devices.clear();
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

// The leaf's name is enough: a supervisor makes it, and only in a cgroup systemd delegated. The lock tells whether another one manages it now.
void kill_trees_left_behind() {
    const auto own = Cgroup::of();
    if (!own || basename_of(*own) != kNodeLeaf) return;
    const auto root = Cgroup::open(parent_of(*own));
    if (!root || !root->lock()) return;
    if (const auto apps = root->child(kAppsGroup)) apps->kill();
}

} // namespace dv::process
