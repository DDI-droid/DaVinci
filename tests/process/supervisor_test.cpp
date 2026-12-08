// Real processes in real cgroups: run in a delegated cgroup (systemd-run --scope -p Delegate=yes).
#include <doctest/doctest.h>

#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>

#include "davinci/process/supervisor.hpp"

using namespace dv::process;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

extern char** environ;

namespace {

constexpr auto kWait = 10s;
constexpr auto kQuiet = 300ms;
constexpr auto kShortGrace = 300ms;
constexpr uint64_t kMiB = uint64_t(1) << 20;

struct Rig {
    std::unique_ptr<Supervisor> sup;
    std::vector<Event> events;
    fs::path dir;

    Rig() {
        std::string error;
        sup = Supervisor::open({}, &error);
        REQUIRE_MESSAGE(sup, error);
        dir = fs::temp_directory_path() / ("dv_process_test_" + std::to_string(::getpid()));
        fs::create_directories(dir);
    }
    ~Rig() {
        sup.reset();
        fs::remove_all(dir);
    }

    LaunchSpec probe(std::vector<std::string> args) {
        LaunchSpec s;
        s.argv = {DV_PROCESS_PROBE};
        s.argv.insert(s.argv.end(), args.begin(), args.end());
        return s;
    }

    Handle launch(const LaunchSpec& s) {
        auto r = sup->launch(s);
        REQUIRE_MESSAGE(r.handle, r.error);
        return r.handle;
    }

    bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = kWait) {
        auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            sup->poll(10, events);
        }
        return true;
    }

    const Event* find(Handle h, Event::Kind k) const {
        for (const auto& e : events) {
            if (e.process == h && e.kind == k) return &e;
        }
        return nullptr;
    }

    const Event& wait(Handle h, Event::Kind k) {
        bool got = until([&] { return find(h, k) != nullptr; });
        REQUIRE(got);
        return *find(h, k);
    }

    std::string log_path(const char* name) const { return (dir / name).string(); }
};

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string read_cgroup(const std::string& path, const char* file) {
    auto g = Cgroup::open(path);
    REQUIRE(g);
    auto v = g->read(file);
    REQUIRE(v);
    if (!v->empty() && v->back() == '\n') v->pop_back();
    return *v;
}

bool readable_within(int fd, std::chrono::milliseconds t) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, int(t.count())) > 0;
}

void drain_socket(int fd) {
    char buf[256];
    while (::recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
}

std::string root_path() {
    auto own = Cgroup::own_path();
    REQUIRE(own);
    return own->substr(0, own->rfind('/'));
}

} // namespace

TEST_CASE("process: open moves the node into its own leaf and prepares the apps group") {
    Rig r;
    auto own = Cgroup::own_path();
    REQUIRE(own);
    CHECK(own->substr(own->rfind('/') + 1) == kNodeLeaf);
    auto apps = Cgroup::open(root_path() + "/" + kAppsGroup);
    REQUIRE(apps);
    auto root = Cgroup::open(root_path());
    for (const auto& c : root->controllers()) {
        if (c == "cpu" || c == "memory" || c == "pids") CHECK(apps->has((c + ".max").c_str()));
    }
}

TEST_CASE("process: a tree starts in its own cgroup and its exit is reported") {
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
    CHECK(slurp(s.log) == "0::" + *path + "\n");
    CHECK_FALSE(Cgroup::open(*path));
    CHECK(r.sup->state(h) == State::Ended);
    CHECK(r.sup->live() == 0);

    SUBCASE("the exit code comes back") {
        Handle h2 = r.launch(r.probe({"exit", "7"}));
        CHECK(r.wait(h2, Event::Kind::Ended).status == ExitStatus{7, 0});
    }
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

TEST_CASE("process: a channel connects the node and the app") {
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
}

TEST_CASE("process: stop ends every process in the tree") {
    Rig r;
    Handle h = r.launch(r.probe({"tree", "3"}));
    REQUIRE(r.until([&] { return r.sup->usage(h)->pids == 4; }));
    REQUIRE(r.sup->stop(h));
    CHECK(r.sup->state(h) == State::Stopping);
    const auto& ended = r.wait(h, Event::Kind::Ended);
    CHECK(ended.requested);
    CHECK(ended.status == ExitStatus{0, SIGTERM});
}

TEST_CASE("process: a tree that ignores SIGTERM is killed when the grace runs out") {
    Rig r;
    Handle h = r.launch(r.probe({"ignore-term", "2"}));
    REQUIRE(r.until([&] { return r.sup->usage(h)->pids == 3; }));
    auto start = std::chrono::steady_clock::now();
    REQUIRE(r.sup->stop(h, kShortGrace));
    const auto& ended = r.wait(h, Event::Kind::Ended);
    CHECK(std::chrono::steady_clock::now() - start >= kShortGrace);
    CHECK(ended.status == ExitStatus{0, SIGKILL});
}

TEST_CASE("process: kill ends the tree at once") {
    Rig r;
    Handle h = r.launch(r.probe({"ignore-term", "2"}));
    REQUIRE(r.until([&] { return r.sup->usage(h)->pids == 3; }));
    REQUIRE(r.sup->kill(h));
    CHECK(r.wait(h, Event::Kind::Ended).status == ExitStatus{0, SIGKILL});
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
    }
}

TEST_CASE("process: limits reach the tree's cgroup and can be lifted") {
    Rig r;
    auto s = r.probe({"sleep"});
    s.limits = {64 * kMiB, 48 * kMiB, 1.5, 50, 16};
    Handle h = r.launch(s);
    auto path = *r.sup->cgroup_path(h);
    CHECK(read_cgroup(path, "memory.max") == std::to_string(64 * kMiB));
    CHECK(read_cgroup(path, "memory.high") == std::to_string(48 * kMiB));
    CHECK(read_cgroup(path, "cpu.max") == "150000 100000");
    CHECK(read_cgroup(path, "cpu.weight") == "50");
    CHECK(read_cgroup(path, "pids.max") == "16");
    REQUIRE(r.sup->set_limits(h, {}));
    CHECK(read_cgroup(path, "memory.max") == "max");
    CHECK(read_cgroup(path, "cpu.max") == "max 100000");
    CHECK(read_cgroup(path, "cpu.weight") == "100");
    CHECK(read_cgroup(path, "pids.max") == "max");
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

TEST_CASE("process: the OOM killer acts inside the tree and is reported") {
    Rig r;
    auto s = r.probe({"alloc", "512", "DV_GO_FD"});
    s.channels = {{"go", "DV_GO_FD"}};
    s.limits.memory_max = 32 * kMiB;
    Handle h = r.launch(s);
    auto g = Cgroup::open(*r.sup->cgroup_path(h));
    if (g->has("memory.swap.max")) REQUIRE(g->write("memory.swap.max", "0"));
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
    REQUIRE(r.until([&] { return r.sup->usage(h)->pids == 3; }));
    auto u = *r.sup->usage(h);
    CHECK(u.memory > 0);
    CHECK(u.cpu_us > 0);
    CHECK_FALSE(r.sup->usage(Handle{999999}));
}

TEST_CASE("process: a launch that cannot start reports why and leaves no cgroup behind") {
    Rig r;
    auto apps = Cgroup::open(root_path() + "/" + kAppsGroup);
    auto before = apps->children().size();
    LaunchSpec s;
    s.argv = {"/nonexistent/dv-no-such-program"};
    auto res = r.sup->launch(s);
    CHECK_FALSE(res.handle);
    CHECK(res.error.find("No such file") != std::string::npos);
    CHECK(apps->children().size() == before);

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

TEST_CASE("process: trees an earlier run left behind are killed when the supervisor opens") {
    { Rig warmup; }
    auto apps = Cgroup::open(root_path() + "/" + kAppsGroup);
    REQUIRE(apps);
    auto stale = apps->make_child("stale-run");
    REQUIRE(stale);
    pid_t pid = 0;
    char* argv[] = {const_cast<char*>(DV_PROCESS_PROBE), const_cast<char*>("sleep"), nullptr};
    REQUIRE(::posix_spawn(&pid, DV_PROCESS_PROBE, nullptr, nullptr, argv, environ) == 0);
    REQUIRE(stale->move_in(pid));

    Rig r;
    CHECK(r.sup->leftovers_killed() >= 1);
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGKILL);
    CHECK_FALSE(apps->child("stale-run"));
}

TEST_CASE("process: dropping the supervisor kills the trees it launched") {
    std::string path;
    pid_t main = 0;
    {
        Rig r;
        Handle h = r.launch(r.probe({"ignore-term", "2"}));
        REQUIRE(r.until([&] { return r.sup->usage(h)->pids == 3; }));
        path = *r.sup->cgroup_path(h);
        main = *r.sup->main_pid(h);
    }
    CHECK_FALSE(Cgroup::open(path));
    CHECK(::kill(main, 0) == -1);
    CHECK(errno == ESRCH);
}
