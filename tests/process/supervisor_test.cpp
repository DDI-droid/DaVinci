// Real processes in real cgroups: run in a delegated cgroup (systemd-run --scope -p Delegate=yes).
#include <doctest/doctest.h>

#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>

#include "davinci/process/supervisor.hpp"
#include "rig.hpp"

using namespace dv::process;
using namespace dv::process::test;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

extern char** environ;

namespace {

constexpr auto kQuiet = 300ms;
constexpr auto kShortGrace = 300ms;
constexpr auto kLongGrace = 20s;
constexpr auto kQuick = 3s;
constexpr uint64_t kMiB = uint64_t(1) << 20;
constexpr size_t kMaxIdleWakeups = 10;
// The kernel reports each cgroup file at most every 10 ms; floods assume half that rate to be sure to fill the queue.
constexpr double kEventsPerFilePerSecond = 50;
constexpr auto kFlood = 1500ms;
constexpr long kMaxFloodTrees = 1024;
constexpr auto kTracerHold = 800ms;

std::string read_cgroup(const std::string& path, const char* file) {
    auto g = Cgroup::open(path);
    REQUIRE(g);
    auto v = g->read(file);
    REQUIRE(v);
    if (!v->empty() && v->back() == '\n') v->pop_back();
    return *v;
}

void drain_socket(int fd) {
    char buf[256];
    while (::recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
}

std::string root_path() {
    auto own = Cgroup::of();
    REQUIRE(own);
    return own->substr(0, own->rfind('/'));
}

std::string host_path(const std::string& cgroup) { return std::string(kCgroupMount) + cgroup; }

bool zombie_children() {
    siginfo_t info{};
    return ::waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid != 0;
}

long sysctl_number(const char* path) {
    std::ifstream in(path);
    long v = -1;
    in >> v;
    return v;
}

void toggle_freeze(const Cgroup& g, bool frozen) {
    REQUIRE(g.freeze(frozen));
    auto deadline = Clock::now() + kWait;
    while (g.events().frozen != frozen && Clock::now() < deadline) {}
    REQUIRE(g.events().frozen == frozen);
}

} // namespace

TEST_CASE("process: open moves the node into its own leaf and prepares the apps group") {
    Rig r;
    auto own = Cgroup::of();
    REQUIRE(own);
    CHECK(own->substr(own->rfind('/') + 1) == kNodeLeaf);
    auto apps = Cgroup::open(root_path() + "/" + kAppsGroup);
    REQUIRE(apps);
    auto root = Cgroup::open(root_path());
    for (const auto& c : root->controllers()) {
        if (c == "cpu" || c == "memory" || c == "pids") CHECK(apps->has((c + ".max").c_str()));
    }
}

TEST_CASE("process: a cgroup systemd did not delegate is never taken over") {
    for (const char* path : {"/init.scope", "/user.slice", "/"}) {
        SupervisorSettings s = Rig::settings();
        s.root = path;
        std::string error;
        CHECK_FALSE(Supervisor::open(s, &error));
        CHECK(error.find("not delegated") != std::string::npos);
    }
}

TEST_CASE("process: a second supervisor on the same cgroup is refused and the first one's trees keep running") {
    Rig r;
    Handle h = r.launch(r.probe({"sleep"}));
    std::string error;
    CHECK_FALSE(Supervisor::open(Rig::settings(), &error));
    CHECK(error.find("another supervisor") != std::string::npos);
    r.sup->poll(int(kQuiet.count()), r.events);
    CHECK(r.sup->state(h) == State::Running);
    CHECK(r.sup->main_pid(h));
}

TEST_CASE("process: a tree starts in its own cgroup, sees only that cgroup, and its exit is reported") {
    Rig r;
    auto s = r.probe({"cgroup"});
    s.log = r.log_path("cgroup.log");
    Handle h = r.launch(s);
    auto path = r.sup->cgroup_path(h);
    REQUIRE(path);
    const auto& ended = r.wait(h, Event::Kind::Ended);
    CHECK(ended.status == ExitStatus{0, 0});
    CHECK_FALSE(ended.requested);
    REQUIRE(r.find(h, Event::Kind::MainExited));
    CHECK(slurp(s.log) == "0::/\n");
    CHECK_FALSE(Cgroup::open(*path));
    CHECK(r.sup->state(h) == State::Ended);
    CHECK(r.sup->live() == 0);

    Handle k = r.launch(r.probe({"sleep"}));
    CHECK(Cgroup::of(*r.sup->main_pid(k)) == r.sup->cgroup_path(k));
    Handle e = r.launch(r.probe({"exit", "7"}));
    CHECK(r.wait(e, Event::Kind::Ended).status == ExitStatus{7, 0});
}

TEST_CASE("process: an app cannot leave its tree or touch the node's cgroup") {
    Rig r;
    auto s = r.probe({"escape", host_path(root_path())});
    s.log = r.log_path("escape.log");
    Handle h = r.launch(s);
    REQUIRE(r.until([&] { return slurp(s.log).find("limit-own-root") != std::string::npos; }));
    CHECK(slurp(s.log) == "join-node denied\nfreeze-node denied\njoin-apps denied\nfreeze-own-root denied\nlimit-own-root denied\n");
    auto node = Cgroup::open(root_path() + "/" + kNodeLeaf);
    CHECK_FALSE(node->events().frozen);
    CHECK(node->procs() == std::vector<pid_t>{::getpid()});
    REQUIRE(r.sup->stop(h));
    CHECK(r.wait(h, Event::Kind::Ended).status.signal == SIGTERM);
}

TEST_CASE("process: SIGTERM reaches processes the app moved into cgroups inside its tree") {
    Rig r;
    auto s = r.probe({"subtree"});
    s.log = r.log_path("subtree.log");
    Handle h = r.launch(s);
    REQUIRE(r.until([&] { return slurp(s.log) == "move-into-sub ok\n"; }));
    auto path = *r.sup->cgroup_path(h);
    auto start = Clock::now();
    REQUIRE(r.sup->stop(h, kLongGrace));
    CHECK(r.wait(h, Event::Kind::Ended).status.signal == SIGTERM);
    CHECK(Clock::now() - start < kQuick);
    CHECK_FALSE(Cgroup::open(path));
}

TEST_CASE("process: the app gets its environment, working directory, log, stdin from /dev/null and no other fds") {
    Rig r;
    auto s = r.probe({"env", "DV_TEST_VAR"});
    s.env = {"DV_TEST_VAR=hello"};
    s.log = r.log_path("env.log");
    r.wait(r.launch(s), Event::Kind::Ended);
    CHECK(slurp(s.log) == "DV_TEST_VAR=hello\n");

    auto c = r.probe({"cwd"});
    c.cwd = r.dir.string();
    c.log = r.log_path("cwd.log");
    r.wait(r.launch(c), Event::Kind::Ended);
    CHECK(slurp(c.log) == r.dir.string() + "\n");

    auto f = r.probe({"fds"});
    f.log = r.log_path("fds.log");
    f.channels = {{"ctl", "DV_CTL_FD"}};
    r.wait(r.launch(f), Event::Kind::Ended);
    std::string fds = slurp(f.log);
    CHECK(fds.find("fd 0 /dev/null") != std::string::npos);
    CHECK(fds.find("fd 1 " + f.log) != std::string::npos);
    CHECK(fds.find("fd 2 " + f.log) != std::string::npos);
    CHECK(fds.find("fd 3 socket:") != std::string::npos);
    CHECK(std::count(fds.begin(), fds.end(), '\n') == 4);
}

TEST_CASE("process: the program is looked up in the app's own PATH") {
    Rig r;
    fs::create_symlink(DV_PROCESS_PROBE, r.dir / "dv-spec-path-probe");
    LaunchSpec s;
    s.argv = {"dv-spec-path-probe", "exit", "9"};
    s.env = {"PATH=" + r.dir.string()};
    CHECK(r.wait(r.launch(s), Event::Kind::Ended).status == ExitStatus{9, 0});
}

TEST_CASE("process: a channel connects the node and the app, without blocking or killing the node") {
    Rig r;
    auto s = r.probe({"echo", "DV_CTL_FD"});
    s.channels = {{"ctl", "DV_CTL_FD"}};
    Handle h = r.launch(s);
    int fd = r.sup->channel(h, "ctl");
    REQUIRE(fd >= 0);
    CHECK(r.sup->channel(h, "other") == -1);
    REQUIRE(::send(fd, "hi", 2, MSG_NOSIGNAL) == 2);
    REQUIRE(readable_within(fd, kWait));
    char buf[16] = {};
    CHECK(std::string(buf, size_t(::recv(fd, buf, sizeof(buf), 0))) == "echo:hi");
    CHECK(r.wait(h, Event::Kind::Ended).status.code == 0);

    SUBCASE("a full channel returns EAGAIN instead of blocking") {
        auto q = r.probe({"sleep"});
        q.channels = {{"ctl", "DV_CTL_FD"}};
        Handle k = r.launch(q);
        int cfd = r.sup->channel(k, "ctl");
        std::vector<char> block(4096, 'x');
        ssize_t n = 0;
        while ((n = ::write(cfd, block.data(), block.size())) > 0) {}
        CHECK(errno == EAGAIN);
    }
    SUBCASE("a write after the app closed its end fails with EPIPE and the node lives") {
        auto q = r.probe({"close-channel", "DV_CTL_FD"});
        q.channels = {{"ctl", "DV_CTL_FD", ChannelKind::Stream}};
        Handle k = r.launch(q);
        int cfd = r.sup->channel(k, "ctl");
        REQUIRE(readable_within(cfd, kWait));
        CHECK(::write(cfd, "x", 1) == -1);
        CHECK(errno == EPIPE);
    }
}

TEST_CASE("process: stop ends every process in the tree") {
    Rig r;
    Handle h = r.launch(r.probe({"tree", "3"}));
    REQUIRE(r.wait_pids(h, 4));
    REQUIRE(r.sup->stop(h));
    CHECK(r.sup->state(h) == State::Stopping);
    const auto& ended = r.wait(h, Event::Kind::Ended);
    CHECK(ended.requested);
    CHECK(ended.status == ExitStatus{0, SIGTERM});
}

TEST_CASE("process: stop wakes stopped processes so SIGTERM can act") {
    Rig r;
    Handle h = r.launch(r.probe({"sleep"}));
    REQUIRE(::kill(*r.sup->main_pid(h), SIGSTOP) == 0);
    auto start = Clock::now();
    REQUIRE(r.sup->stop(h, kLongGrace));
    CHECK(r.wait(h, Event::Kind::Ended).status == ExitStatus{0, SIGTERM});
    CHECK(Clock::now() - start < kQuick);
}

TEST_CASE("process: a tree that ignores SIGTERM is killed when the grace runs out, and poll() then stays idle") {
    Rig r;
    Handle h = r.launch(r.probe({"ignore-term", "2"}));
    REQUIRE(r.wait_pids(h, 3));
    auto start = Clock::now();
    REQUIRE(r.sup->stop(h, kShortGrace));
    CHECK(r.idle_wakeups_until(h, Event::Kind::Ended) < kMaxIdleWakeups);
    CHECK(Clock::now() - start >= kShortGrace);
    CHECK(r.find(h, Event::Kind::Ended)->status == ExitStatus{0, SIGKILL});

    SUBCASE("a later stop with a shorter grace shortens it") {
        Handle k = r.launch(r.probe({"ignore-term", "1"}));
        REQUIRE(r.wait_pids(k, 2));
        auto t = Clock::now();
        REQUIRE(r.sup->stop(k, kLongGrace));
        REQUIRE(r.sup->stop(k, kShortGrace));
        r.wait(k, Event::Kind::Ended);
        CHECK(Clock::now() - t < kQuick);
    }
}

TEST_CASE("process: kill ends the tree at once") {
    Rig r;
    Handle h = r.launch(r.probe({"ignore-term", "2"}));
    REQUIRE(r.wait_pids(h, 3));
    REQUIRE(r.sup->kill(h));
    CHECK(r.wait(h, Event::Kind::Ended).status == ExitStatus{0, SIGKILL});
    CHECK_FALSE(r.sup->kill(h));
}

TEST_CASE("process: the end is reported even when something else reaped the main process") {
    Rig r;
    SUBCASE("SIGCHLD ignored") {
        struct Ignored {
            Ignored() { ::signal(SIGCHLD, SIG_IGN); }
            ~Ignored() { ::signal(SIGCHLD, SIG_DFL); }
        } ignored;
        Handle h = r.launch(r.probe({"exit", "3"}));
        CHECK(r.idle_wakeups_until(h, Event::Kind::Ended) < kMaxIdleWakeups);
        CHECK(r.find(h, Event::Kind::MainExited)->status.reaped_elsewhere);
        CHECK(r.find(h, Event::Kind::Ended)->status.reaped_elsewhere);
    }
    SUBCASE("waitpid elsewhere in the node") {
        Handle h = r.launch(r.probe({"exit", "5"}));
        int status = 0;
        REQUIRE(::waitpid(*r.sup->main_pid(h), &status, 0) > 0);
        CHECK(r.idle_wakeups_until(h, Event::Kind::Ended) < kMaxIdleWakeups);
        CHECK(r.find(h, Event::Kind::MainExited)->status.reaped_elsewhere);
    }
}

TEST_CASE("process: a tree ends with its main process unless the spec lets it outlive it") {
    Rig r;
    Handle h = r.launch(r.probe({"tree-exit", "2"}));
    const auto& ended = r.wait(h, Event::Kind::Ended);
    CHECK(ended.status == ExitStatus{0, 0});
    CHECK_FALSE(ended.requested);

    auto s = r.probe({"tree-exit", "2"});
    s.outlives_main = true;
    Handle k = r.launch(s);
    r.wait(k, Event::Kind::MainExited);
    r.sup->poll(int(kQuiet.count()), r.events);
    CHECK(r.sup->state(k) == State::Running);
    CHECK(r.sup->usage(k)->pids == 2);
    CHECK_FALSE(r.sup->main_pid(k));
    r.sup->stop(k);
    CHECK(r.wait(k, Event::Kind::Ended).requested);
}

TEST_CASE("process: pause freezes the whole tree and resume thaws it") {
    Rig r;
    auto s = r.probe({"beat", "DV_BEAT_FD"});
    s.channels = {{"beat", "DV_BEAT_FD"}};
    Handle h = r.launch(s);
    int fd = r.sup->channel(h, "beat");
    REQUIRE(readable_within(fd, kWait));

    REQUIRE(r.sup->pause(h));
    r.wait(h, Event::Kind::Paused);
    CHECK(r.sup->state(h) == State::Paused);
    CHECK(read_cgroup(*r.sup->cgroup_path(h), "cgroup.freeze") == "1");
    drain_socket(fd);
    CHECK_FALSE(readable_within(fd, kQuiet));
    CHECK_FALSE(r.sup->pause(h));

    REQUIRE(r.sup->resume(h));
    r.wait(h, Event::Kind::Resumed);
    CHECK(r.sup->state(h) == State::Running);
    CHECK(readable_within(fd, kWait));

    SUBCASE("stop on a paused tree thaws it so SIGTERM can act") {
        REQUIRE(r.sup->pause(h));
        r.events.clear();
        r.wait(h, Event::Kind::Paused);
        REQUIRE(r.sup->stop(h));
        CHECK(r.wait(h, Event::Kind::Ended).status == ExitStatus{0, SIGTERM});
        CHECK_FALSE(r.sup->resume(h));
    }
    SUBCASE("stop while pausing ends the tree and reports no pause") {
        REQUIRE(r.sup->pause(h));
        r.events.clear();
        REQUIRE(r.sup->stop(h));
        CHECK(r.wait(h, Event::Kind::Ended).status == ExitStatus{0, SIGTERM});
        CHECK(r.count(h, Event::Kind::Resumed) == 0);
    }
}

TEST_CASE("process: Paused and Resumed always come in pairs and in order") {
    Rig r;
    Handle h = r.launch(r.probe({"sleep"}));
    for (int i = 0; i < 5; ++i) {
        REQUIRE(r.sup->pause(h));
        REQUIRE(r.sup->resume(h));
    }
    r.sup->poll(int(kQuiet.count()), r.events);
    CHECK(r.count(h, Event::Kind::Paused) == r.count(h, Event::Kind::Resumed));
    for (size_t i = 0; i + 1 < r.events.size(); ++i) {
        if (r.events[i].kind == Event::Kind::Paused) CHECK(r.events[i + 1].kind == Event::Kind::Resumed);
    }
    r.events.clear();
    REQUIRE(r.sup->pause(h));
    REQUIRE(r.sup->kill(h));
    r.wait(h, Event::Kind::Ended);
    CHECK(r.events.back().kind == Event::Kind::Ended);
    CHECK(r.count(h, Event::Kind::Resumed) == 0);

    SUBCASE("a tree under a frozen ancestor resumes once the ancestor thaws") {
        Handle k = r.launch(r.probe({"sleep"}));
        auto apps = Cgroup::open(root_path() + "/" + kAppsGroup);
        REQUIRE(r.sup->pause(k));
        r.wait(k, Event::Kind::Paused);
        toggle_freeze(*apps, true);
        REQUIRE(r.sup->resume(k));
        r.sup->poll(int(kQuiet.count()), r.events);
        CHECK(r.sup->state(k) == State::Resuming);
        toggle_freeze(*apps, false);
        r.wait(k, Event::Kind::Resumed);
        CHECK(r.sup->state(k) == State::Running);
    }
}

TEST_CASE("process: limits reach the tree's cgroup, cap memory with swap, and can be lifted") {
    Rig r;
    auto s = r.probe({"sleep"});
    s.limits = {64 * kMiB, 48 * kMiB, 1.5, 50, 16};
    Handle h = r.launch(s);
    auto path = *r.sup->cgroup_path(h);
    CHECK(read_cgroup(path, "memory.max") == std::to_string(64 * kMiB));
    CHECK(read_cgroup(path, "memory.high") == std::to_string(48 * kMiB));
    if (Cgroup::open(path)->has("memory.swap.max")) CHECK(read_cgroup(path, "memory.swap.max") == "0");
    CHECK(read_cgroup(path, "cpu.max") == "150000 100000");
    CHECK(read_cgroup(path, "cpu.weight") == "50");
    CHECK(read_cgroup(path, "pids.max") == "16");
    CHECK_FALSE(r.sup->set_limits(h, {}));
    CHECK(read_cgroup(path, "memory.max") == "max");
    if (Cgroup::open(path)->has("memory.swap.max")) CHECK(read_cgroup(path, "memory.swap.max") == "max");
    CHECK(read_cgroup(path, "cpu.max") == "max 100000");
    CHECK(read_cgroup(path, "cpu.weight") == "100");
    CHECK(read_cgroup(path, "pids.max") == "max");

    Limits bad;
    bad.cpus = 0.001;
    auto why = r.sup->set_limits(h, bad);
    REQUIRE(why);
    CHECK(why->find("cpus") != std::string::npos);
    CHECK(read_cgroup(path, "cpu.max") == "max 100000");
    s.limits = bad;
    CHECK(r.sup->launch(s).error.find("cpus") != std::string::npos);
}

TEST_CASE("process: pids.max caps the tree's forks") {
    Rig r;
    auto s = r.probe({"forks", "20"});
    s.limits.pids_max = 5;
    s.log = r.log_path("forks.log");
    Handle h = r.launch(s);
    REQUIRE(r.until([&] { return slurp(s.log).find("forked") != std::string::npos; }));
    CHECK(slurp(s.log) == "forked 4\n");
    r.sup->kill(h);
    r.wait(h, Event::Kind::Ended);
}

TEST_CASE("process: memory_max caps memory even where swap exists, and the OOM kill is reported") {
    Rig r;
    auto s = r.probe({"alloc", "512", "DV_GO_FD"});
    s.channels = {{"go", "DV_GO_FD"}};
    s.limits.memory_max = 32 * kMiB;
    Handle h = r.launch(s);
    REQUIRE(::send(r.sup->channel(h, "go"), "g", 1, MSG_NOSIGNAL) == 1);
    const auto& oom = r.wait(h, Event::Kind::OutOfMemory);
    CHECK(oom.oom_kills >= 1);
    const auto& ended = r.wait(h, Event::Kind::Ended);
    CHECK(ended.status == ExitStatus{0, SIGKILL});
    CHECK(ended.oom_kills >= 1);
}

TEST_CASE("process: usage reads the tree's memory, CPU time and process count") {
    Rig r;
    Handle h = r.launch(r.probe({"tree", "2"}));
    REQUIRE(r.wait_pids(h, 3));
    auto u = *r.sup->usage(h);
    CHECK(u.memory > 0);
    CHECK(u.cpu_us > 0);
    CHECK_FALSE(r.sup->usage(Handle{999999}));
}

TEST_CASE("process: a launch that cannot start reports why and leaves no cgroup or zombie behind") {
    Rig r;
    auto apps = Cgroup::open(root_path() + "/" + kAppsGroup);
    auto before = apps->children().size();
    LaunchSpec s;
    s.argv = {"/nonexistent/dv-no-such-program"};
    auto res = r.sup->launch(s);
    CHECK_FALSE(res.handle);
    CHECK(res.error.find("No such file") != std::string::npos);
    CHECK(apps->children().size() == before);
    CHECK_FALSE(zombie_children());
    CHECK(r.sup->live() == 0);

    s.argv = {DV_PROCESS_PROBE};
    s.limits.cpu_weight = kCpuWeightMax + 1;
    CHECK_FALSE(r.sup->launch(s).handle);
    CHECK(apps->children().size() == before);
}

TEST_CASE("process: a preloaded library runs before the app") {
    Rig r;
    auto s = r.probe({"exit", "0"});
    s.preload = {{PreloadKind::Library, DV_PRELOAD_PROBE, ""}};
    s.log = r.log_path("preload.log");
    r.wait(r.launch(s), Event::Kind::Ended);
    CHECK(slurp(s.log) == "dv-preload-probe loaded\n");
}

TEST_CASE("process: trees an earlier run left behind are killed at open, without waiting, and removed by poll") {
    { Rig warmup; }
    auto apps = Cgroup::open(root_path() + "/" + kAppsGroup);
    REQUIRE(apps);
    auto stale = apps->make_child("stale-run");
    REQUIRE(stale);
    auto nested = stale->make_child("inner");
    REQUIRE(nested);
    pid_t pids[2] = {};
    char* argv[] = {const_cast<char*>(DV_PROCESS_PROBE), const_cast<char*>("sleep"), nullptr};
    for (pid_t& pid : pids) REQUIRE(::posix_spawn(&pid, DV_PROCESS_PROBE, nullptr, nullptr, argv, environ) == 0);
    REQUIRE(stale->move_in(pids[0]));
    REQUIRE(nested->move_in(pids[1]));

    auto start = Clock::now();
    Rig r;
    CHECK(Clock::now() - start < kQuick);
    CHECK(r.sup->leftovers_killed() == 1);
    CHECK(r.sup->live() == 0);
    for (pid_t pid : pids) {
        int status = 0;
        REQUIRE(::waitpid(pid, &status, 0) == pid);
        CHECK(WIFSIGNALED(status));
        CHECK(WTERMSIG(status) == SIGKILL);
    }
    CHECK(r.until([&] { return !apps->child("stale-run"); }));
    CHECK(r.events.empty());
}

TEST_CASE("process: a full inotify queue loses no ending") {
    long queue = sysctl_number("/proc/sys/fs/inotify/max_queued_events");
    auto seconds = std::chrono::duration<double>(kFlood).count();
    long trees = long(std::ceil(1.5 * double(queue) / (kEventsPerFilePerSecond * seconds)));
    REQUIRE_MESSAGE(trees <= kMaxFloodTrees, "fs.inotify.max_queued_events " << queue << " needs too many trees to fill");
    Rig r;
    auto t = r.probe({"tree-exit", "2"});
    t.outlives_main = true;
    Handle h = r.launch(t);
    r.wait(h, Event::Kind::MainExited);
    std::vector<Cgroup> flood;
    for (long i = 0; i < trees; ++i) flood.push_back(*Cgroup::open(*r.sup->cgroup_path(r.launch(r.probe({"sleep"})))));
    for (auto end = Clock::now() + kFlood; Clock::now() < end;) {
        for (const auto& g : flood) toggle_freeze(g, true);
        for (const auto& g : flood) toggle_freeze(g, false);
    }
    REQUIRE(Cgroup::open(*r.sup->cgroup_path(h))->kill());
    CHECK(r.wait(h, Event::Kind::Ended).status == ExitStatus{0, 0});
}

TEST_CASE("process: dropping the supervisor kills and reaps its trees, all at once") {
    std::string path;
    pid_t main = 0;
    {
        Rig r;
        std::vector<Handle> hs;
        for (int i = 0; i < 4; ++i) hs.push_back(r.launch(r.probe({"ignore-term", "2"})));
        for (Handle h : hs) REQUIRE(r.wait_pids(h, 3));
        path = *r.sup->cgroup_path(hs[0]);
        main = *r.sup->main_pid(hs[0]);
        auto start = Clock::now();
        r.sup.reset();
        CHECK(Clock::now() - start < kQuick);
    }
    CHECK_FALSE(Cgroup::open(path));
    CHECK(::kill(main, 0) == -1);
    CHECK(errno == ESRCH);
}

namespace {

std::string shell_output(const std::string& command) {
    std::string out;
    if (FILE* f = ::popen(command.c_str(), "r")) {
        char buf[256];
        while (std::fgets(buf, sizeof(buf), f)) out += buf;
        ::pclose(f);
    }
    if (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

} // namespace

TEST_CASE("process: a user scope systemd did not delegate is refused, even inside the user's own manager") {
    std::string unit = "dv-process-test-" + std::to_string(::getpid());
    pid_t pid = 0;
    std::string run = std::string("systemd-run --user --scope --quiet --unit=") + unit + " " + DV_PROCESS_PROBE + " sleep";
    char* argv[] = {const_cast<char*>("/bin/sh"), const_cast<char*>("-c"), run.data(), nullptr};
    REQUIRE(::posix_spawn(&pid, "/bin/sh", nullptr, nullptr, argv, environ) == 0);
    std::string path;
    for (auto deadline = Clock::now() + kWait; path.empty() && Clock::now() < deadline;) {
        path = shell_output("systemctl --user show --property=ControlGroup --value " + unit + ".scope");
    }
    REQUIRE_FALSE(path.empty());
    SupervisorSettings s = Rig::settings();
    s.root = path;
    std::string error;
    CHECK_FALSE(Supervisor::open(s, &error));
    CHECK(error.find("not delegated") != std::string::npos);
    CHECK(Cgroup::open(path)->procs().size() == 1);
    shell_output("systemctl --user stop " + unit + ".scope");
    ::waitpid(pid, nullptr, 0);
}

TEST_CASE("process: a tree has its own empty runtime and X socket directories and cannot reach the user's systemd") {
    Rig r;
    auto s = r.probe({"runtime"});
    s.log = r.log_path("runtime.log");
    r.wait(r.launch(s), Event::Kind::Ended);
    CHECK(slurp(s.log) == "entries 0\nbus unset\nx11 own 0\n");

    auto u = r.probe({"user-manager"});
    u.log = r.log_path("user-manager.log");
    Handle h = r.launch(u);
    CHECK(r.wait(h, Event::Kind::Ended).status.code == 0);
    std::string out = slurp(u.log);
    CHECK(out.find("systemd-run exited ") != std::string::npos);
    CHECK(out.find("systemd-run exited 0") == std::string::npos);
}

TEST_CASE("process: the app's loader variables reach the app and never davinci-launch") {
    Rig r;
    fs::path libs = r.dir / "bad-libs";
    fs::create_directories(libs);
    std::ofstream(libs / "libstdc++.so.6") << "not a library";
    LaunchSpec s;
    s.argv = {"printenv", "LD_LIBRARY_PATH"};
    s.env = {"LD_LIBRARY_PATH=" + libs.string()};
    s.log = r.log_path("loader.log");
    CHECK(r.wait(r.launch(s), Event::Kind::Ended).status == ExitStatus{0, 0});
    CHECK(slurp(s.log) == libs.string() + "\n");
}

TEST_CASE("process: a main process a tracer holds ends the tree without poll() spinning") {
    Rig r;
    auto s = r.probe({"traceable-exit", "DV_GO_FD"});
    s.channels = {{"go", "DV_GO_FD"}};
    s.log = r.log_path("traced.log");
    Handle h = r.launch(s);
    REQUIRE(r.until([&] { return slurp(s.log) == "ready\n"; }));
    pid_t main = *r.sup->main_pid(h);
    int seized[2];
    REQUIRE(::pipe(seized) == 0);
    pid_t tracer = ::fork();
    if (tracer == 0) {
        char ok = ::ptrace(PTRACE_SEIZE, main, nullptr, nullptr) == 0 ? 1 : 0;
        [[maybe_unused]] ssize_t w = ::write(seized[1], &ok, 1);
        std::this_thread::sleep_for(kTracerHold);
        ::waitpid(main, nullptr, __WALL);
        ::_exit(0);
    }
    char ok = 0;
    REQUIRE(::read(seized[0], &ok, 1) == 1);
    REQUIRE(ok == 1);
    REQUIRE(::send(r.sup->channel(h, "go"), "g", 1, MSG_NOSIGNAL) == 1);
    CHECK(r.idle_wakeups_until(h, Event::Kind::Ended) < kMaxIdleWakeups);
    ::waitpid(tracer, nullptr, 0);
    ::close(seized[0]);
    ::close(seized[1]);
}

TEST_CASE("process: a plain fork of the node does not keep the delegated cgroup locked") {
    auto first = std::make_unique<Rig>();
    pid_t child = ::fork();
    if (child == 0) {
        std::this_thread::sleep_for(kWait);
        ::_exit(0);
    }
    first.reset();
    std::string error;
    CHECK_MESSAGE(Supervisor::open(Rig::settings(), &error), error);
    ::kill(child, SIGKILL);
    ::waitpid(child, nullptr, 0);
}

TEST_CASE("process: a pad kind must be one the node knows") {
    LaunchSpec s;
    s.argv = {"true"};
    s.pads = {"gamepad", "dualsense", "switch-pro", "no-such-pad"};
    CHECK(invalid(s) == "unknown pad kind no-such-pad");
}

TEST_CASE("process: a launch spec's devices are paths under /dev") {
    LaunchSpec s;
    s.argv = {"true"};
    for (const char* bad : {"/etc/passwd", "/dev/../etc/passwd", "/dev/a b", "/dev/a\nraw /dev/b", "/dev/", "dev/kvm"}) {
        s.devices = {bad};
        CHECK_MESSAGE(invalid(s), bad);
    }
    s.devices = {"/dev/kvm", "/dev/dri"};
    CHECK_FALSE(invalid(s));
}

TEST_CASE("process: a tree has a /dev of its own: basic devices, the host's GPUs, the spec's devices, new terminals, its own shm") {
    Rig r;
    auto held = r.probe({"dev", "hold"});
    held.log = r.log_path("dev-held.log");
    Handle h = r.launch(held);
    REQUIRE(r.until([&] { return slurp(held.log).find("shm-write") != std::string::npos; }));
    auto s = r.probe({"dev"});
    s.log = r.log_path("dev.log");
    s.devices = {"/dev/kmsg"};
    CHECK(r.wait(r.launch(s), Event::Kind::Ended).status == ExitStatus{});
    std::string out = slurp(s.log), held_out = slurp(held.log);
    INFO(out);
    auto shows = [&](const std::string& name) { return out.find("dev " + name + "\n") != std::string::npos; };
    for (const char* name : {"null", "zero", "full", "random", "urandom", "tty", "stdin", "stdout", "stderr", "fd", "ptmx",
                             "pts", "shm", "input", "kmsg"}) {
        CHECK_MESSAGE(shows(name), name);
    }
    if (::access("/dev/udmabuf", F_OK) == 0) CHECK(shows("udmabuf"));
    if (::access("/dev/dri", F_OK) == 0) CHECK(shows("dri"));
    CHECK_FALSE(shows("uhid"));
    CHECK(held_out.find("dev kmsg\n") == std::string::npos);
    CHECK(out.find("pty ok\n") != std::string::npos);
    CHECK(out.find("null ok\n") != std::string::npos);
    CHECK(out.find("shm 0\n") != std::string::npos);
    CHECK(out.find("shm-write ok\n") != std::string::npos);
    REQUIRE(r.sup->stop(h));
    r.wait(h, Event::Kind::Ended);
}

#ifdef DV_PAD_PROBE
namespace {

// CI sets DV_REQUIRE_UHID, so there a missing /dev/uhid fails instead of skipping.
bool has_uhid() {
    if (::access(kUhidPath, R_OK | W_OK) == 0) return true;
    REQUIRE_FALSE(std::getenv("DV_REQUIRE_UHID"));
    MESSAGE("no usable /dev/uhid: pad tests skipped");
    return false;
}

LaunchSpec pad_probe(Rig& r, const char* mode, std::vector<std::string> pads, const char* log) {
    LaunchSpec s;
    s.argv = {DV_PAD_PROBE, mode};
    s.pads = std::move(pads);
    s.log = r.log_path(log);
    s.env = {"ASAN_OPTIONS=detect_leaks=0"};
    return s;
}

std::vector<std::string> lines_with(const std::string& text, const std::string& prefix) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.compare(0, prefix.size(), prefix) == 0) out.push_back(line.substr(prefix.size()));
    }
    return out;
}

} // namespace

TEST_CASE("process: a tree sees its own pads as joysticks, through libudev and SDL, and never another tree's") {
    if (!has_uhid()) return;
    Rig r;
    auto other = pad_probe(r, "hold", {"gamepad", "gamepad"}, "other.log");
    Handle held = r.launch(other);
    REQUIRE(r.until([&] { return slurp(other.log).find("sdl ") != std::string::npos; }));
    auto own = pad_probe(r, "list", {"gamepad"}, "own.log");
    r.wait(r.launch(own), Event::Kind::Ended);
    auto bare = pad_probe(r, "list", {}, "bare.log");
    r.wait(r.launch(bare), Event::Kind::Ended);

    std::string seen = slurp(own.log), theirs = slurp(other.log), none = slurp(bare.log);
    CHECK_MESSAGE(lines_with(seen, "sdl ") == std::vector<std::string>{"1"}, seen);
    CHECK_MESSAGE(lines_with(theirs, "sdl ") == std::vector<std::string>{"2"}, theirs);
    CHECK_MESSAGE(lines_with(none, "sdl ") == std::vector<std::string>{"0"}, none);
    CHECK(lines_with(none, "node ").empty());
    CHECK(lines_with(none, "udev ").empty());
    auto names = lines_with(seen, "sdl-name ");
    REQUIRE(names.size() == 1);
    CHECK(names[0].find("DaVinci") != std::string::npos);

    auto own_nodes = lines_with(seen, "node ");
    REQUIRE_FALSE(own_nodes.empty());
    for (const auto& node : lines_with(theirs, "node ")) {
        CHECK(std::find(own_nodes.begin(), own_nodes.end(), node) == own_nodes.end());
    }
    for (const auto& udev_node : lines_with(seen, "udev ")) {
        std::string name = udev_node.substr(udev_node.rfind('/') + 1);
        CHECK(std::find(own_nodes.begin(), own_nodes.end(), name) != own_nodes.end());
    }
    CHECK_FALSE(lines_with(seen, "udev ").empty());
    REQUIRE(r.sup->stop(held));
    r.wait(held, Event::Kind::Ended);
}

TEST_CASE("process: the state the node sends a pad reaches the app as joystick input") {
    if (!has_uhid()) return;
    Rig r;
    auto s = pad_probe(r, "press", {"gamepad"}, "press.log");
    Handle h = r.launch(s);
    REQUIRE(r.until([&] { return slurp(s.log).find("ready\n") != std::string::npos; }));
    GamepadState state;
    state.buttons = button_bit(PadButton::South);
    REQUIRE(r.sup->pad(h, 0));
    CHECK(r.sup->pad(h, 0)->send(state));
    CHECK(r.wait(h, Event::Kind::Ended).status.code == 0);
    CHECK_MESSAGE(slurp(s.log).find("pressed\n") != std::string::npos, slurp(s.log));
    CHECK_FALSE(r.sup->pad(h, 0));
}

namespace {

constexpr std::chrono::seconds kDriveTime{30};
constexpr uint16_t kFullStrength = 0xFFFF;
constexpr uint16_t kHalfStrength = 0x80 * 257; // SDL's 0x8000 as a DualSense motor byte, back to 16 bits
constexpr float kTurnRadiansPerSecond = 1.0f;

struct Driven {
    std::string log;
    ExitStatus status;
    std::vector<PadFeedback> feedback;

    bool printed(const std::string& line) const { return log.find(line + "\n") != std::string::npos; }
    bool any(const std::function<bool(const PadFeedback&)>& wanted) const {
        return std::any_of(feedback.begin(), feedback.end(), wanted);
    }
};

// A tree with one pad of `kind` running pad_probe drive: the node sends `state` until the probe exits, and keeps
// what comes back.
Driven drive_pad(Rig& r, const char* kind, const GamepadState& state) {
    auto s = pad_probe(r, "drive", {kind}, (std::string(kind) + ".log").c_str());
    Handle h = r.launch(s);
    bool ended = r.until([&] {
        Pad* pad = r.sup->pad(h, 0);
        if (pad && slurp(s.log).find("ready\n") != std::string::npos) pad->send(state);
        return r.find(h, Event::Kind::Ended) != nullptr;
    }, kDriveTime);
    Driven d{slurp(s.log), {}, {}};
    REQUIRE_MESSAGE(ended, d.log);
    d.status = r.find(h, Event::Kind::Ended)->status;
    for (const Event& e : r.events) {
        if (e.process == h && e.kind == Event::Kind::PadFeedback && e.slot == 0) d.feedback.push_back(e.feedback);
    }
    return d;
}

GamepadState start_turning_touching() {
    GamepadState state;
    state.buttons = button_bit(PadButton::Start);
    state.gyro = {kTurnRadiansPerSecond, 0, 0};
    state.touch[0] = {true, 0.5f, 0.5f};
    return state;
}

} // namespace

TEST_CASE("process: a DualSense pad is a PS5 controller to SDL, with motion and touchpad, and its lights and rumble come back") {
    if (!has_uhid()) return;
    Rig r;
    Driven d = drive_pad(r, "dualsense", start_turning_touching());
    INFO(d.log);
    CHECK(d.status == ExitStatus{});
    CHECK(d.printed("type ps5"));
    CHECK(d.printed("pressed"));
    CHECK(d.printed("gyro"));
    CHECK(d.printed("touch"));
    CHECK(d.any([](const PadFeedback& f) { return f.light.has_value(); }));
    CHECK(d.any([](const PadFeedback& f) { return f.player_lights.value_or(0) != 0; }));
    CHECK(d.printed("rumble 0"));
    CHECK(d.any([](const PadFeedback& f) { return f.rumble_strong == kFullStrength && f.rumble_weak == kHalfStrength; }));
    // SDL sets the light through hidraw; through evdev it has no way to.
    if (d.log.find("path /dev/hidraw") != std::string::npos) {
        CHECK(d.any([](const PadFeedback& f) { return f.light == std::array<uint8_t, 3>{0x11, 0x22, 0x33}; }));
    }
}

TEST_CASE("process: a Switch Pro pad is a Switch Pro Controller to SDL, with motion, and its player lights and rumble come back") {
    if (!has_uhid()) return;
    Rig r;
    Driven d = drive_pad(r, "switch-pro", start_turning_touching());
    INFO(d.log);
    CHECK(d.status == ExitStatus{});
    CHECK(d.printed("type switch-pro"));
    CHECK(d.printed("pressed"));
    CHECK(d.printed("gyro"));
    CHECK(d.any([](const PadFeedback& f) { return f.player_lights.value_or(0) != 0; }));
    CHECK(d.printed("rumble 0"));
    CHECK(d.any([](const PadFeedback& f) { return f.rumble_strong > 0; }));
}
#endif
