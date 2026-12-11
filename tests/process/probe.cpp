// A child program the process tests launch; each mode exercises one supervision behaviour.
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr auto kBeat = std::chrono::milliseconds(5);
constexpr size_t kPage = 4096;
constexpr size_t kMiB = size_t(1) << 20;
constexpr const char* kOwnView = "/sys/fs/cgroup";
constexpr const char* kX11SocketDir = "/tmp/.X11-unix";
constexpr const char* kDevDir = "/dev";
constexpr const char* kShmDir = "/dev/shm";
constexpr mode_t kShmFileMode = 0600;

[[noreturn]] void sleep_forever() {
    for (;;) ::pause();
}

bool write_file(const std::string& path, const std::string& text) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = ::write(fd, text.data(), text.size()) == ssize_t(text.size());
    ::close(fd);
    return ok;
}

void report(const char* what, bool ok) {
    std::printf("%s %s\n", what, ok ? "ok" : "denied");
}

// Tries to leave its tree or reach the node's cgroup, then waits to be stopped.
int escape(const std::string& root) {
    std::string pid = std::to_string(::getpid());
    report("join-node", write_file(root + "/node/cgroup.procs", pid));
    report("freeze-node", write_file(root + "/node/cgroup.freeze", "1"));
    report("join-apps", write_file(root + "/apps/cgroup.procs", pid));
    report("freeze-own-root", write_file(std::string(kOwnView) + "/cgroup.freeze", "1"));
    report("limit-own-root", write_file(std::string(kOwnView) + "/pids.max", "max"));
    std::fflush(stdout);
    sleep_forever();
}

// Moves a child into a cgroup it makes inside its own tree, then waits to be stopped.
int subtree() {
    std::string sub = std::string(kOwnView) + "/sub";
    if (::mkdir(sub.c_str(), 0755) != 0) return 1;
    pid_t child = ::fork();
    if (child == 0) sleep_forever();
    report("move-into-sub", write_file(sub + "/cgroup.procs", std::to_string(child)));
    std::fflush(stdout);
    sleep_forever();
}

int channel_fd(const char* var) {
    const char* v = std::getenv(var);
    return v ? std::atoi(v) : -1;
}

void spawn_sleepers(int n) {
    for (int i = 0; i < n; ++i) {
        if (::fork() == 0) sleep_forever();
    }
}

int list_fds() {
    DIR* d = ::opendir("/proc/self/fd");
    int own = ::dirfd(d);
    while (dirent* e = ::readdir(d)) {
        if (e->d_name[0] == '.' || std::atoi(e->d_name) == own) continue;
        char target[256] = {};
        std::string link = std::string("/proc/self/fd/") + e->d_name;
        ssize_t n = ::readlink(link.c_str(), target, sizeof(target) - 1);
        std::printf("fd %s %s\n", e->d_name, n > 0 ? target : "?");
    }
    ::closedir(d);
    return 0;
}

int print_file(const char* path) {
    FILE* f = std::fopen(path, "r");
    if (!f) return 1;
    char line[512];
    while (std::fgets(line, sizeof(line), f)) std::fputs(line, stdout);
    std::fclose(f);
    return 0;
}

void wait_for_go(const char* var) {
    char b;
    if (*var) ::recv(channel_fd(var), &b, 1, 0);
}

int beat(const char* var) {
    int fd = channel_fd(var);
    for (char b = 0;; ++b) {
        if (::send(fd, &b, 1, MSG_NOSIGNAL) != 1) return 1;
        std::this_thread::sleep_for(kBeat);
    }
}

int echo(const char* var) {
    int fd = channel_fd(var);
    char buf[64];
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) return 1;
    std::string reply = "echo:" + std::string(buf, size_t(n));
    return ::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL) == ssize_t(reply.size()) ? 0 : 1;
}

int alloc(size_t mib, const char* go_var) {
    wait_for_go(go_var);
    std::vector<char*> blocks;
    for (size_t i = 0; i < mib; ++i) {
        char* b = static_cast<char*>(std::malloc(kMiB));
        for (size_t off = 0; off < kMiB; off += kPage) b[off] = 1;
        blocks.push_back(b);
    }
    std::printf("allocated %zu\n", mib);
    return 0;
}

int visible_entries(const char* dir) {
    int entries = 0;
    if (DIR* d = dir ? ::opendir(dir) : nullptr) {
        while (dirent* e = ::readdir(d)) entries += e->d_name[0] != '.';
        ::closedir(d);
    }
    return entries;
}

// What the tree's runtime and X socket directories hold, whose the latter is, and whether the session bus is named.
int runtime() {
    std::printf("entries %d\nbus %s\n", visible_entries(std::getenv("XDG_RUNTIME_DIR")),
                std::getenv("DBUS_SESSION_BUS_ADDRESS") ? "set" : "unset");
    struct stat x11 {};
    bool own = ::stat(kX11SocketDir, &x11) == 0 && x11.st_uid == ::getuid();
    std::printf("x11 %s %d\n", own ? "own" : "foreign", visible_entries(kX11SocketDir));
    return 0;
}

// What the tree's /dev holds, whether its terminals and /dev/null work, and what its /dev/shm held before this wrote
// to it; "hold" then waits to be stopped.
int dev(const char* then) {
    std::vector<std::string> names;
    if (DIR* d = ::opendir(kDevDir)) {
        while (dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') names.emplace_back(e->d_name);
        }
        ::closedir(d);
    }
    std::sort(names.begin(), names.end());
    for (const auto& n : names) std::printf("dev %s\n", n.c_str());
    int master = ::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    bool pty = master >= 0 && ::grantpt(master) == 0 && ::unlockpt(master) == 0 && ::ptsname(master) &&
               ::open(::ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC) >= 0;
    report("pty", pty);
    report("null", write_file("/dev/null", "x"));
    std::printf("shm %d\n", visible_entries(kShmDir));
    report("shm-write", ::creat((std::string(kShmDir) + "/dv_probe_" + std::to_string(::getpid())).c_str(), kShmFileMode) >= 0);
    std::fflush(stdout);
    if (then && std::string(then) == "hold") sleep_forever();
    return 0;
}

// Asks the user's systemd for a scope of its own, which would put a process outside the tree.
int user_manager(const char* self) {
    pid_t pid = ::fork();
    if (pid == 0) {
        ::execlp("systemd-run", "systemd-run", "--user", "--scope", "--quiet", self, "sleep", nullptr);
        ::_exit(126);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    std::printf("systemd-run exited %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return 0;
}

int forks(int n) {
    int made = 0;
    for (int i = 0; i < n; ++i) {
        pid_t pid = ::fork();
        if (pid == 0) sleep_forever();
        if (pid > 0) ++made;
    }
    std::printf("forked %d\n", made);
    std::fflush(stdout);
    sleep_forever();
}

} // namespace

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "";
    const char* arg = argc > 2 ? argv[2] : "";
    const char* arg2 = argc > 3 ? argv[3] : "";
    if (mode == "exit") return std::atoi(arg);
    if (mode == "cgroup") return print_file("/proc/self/cgroup");
    if (mode == "env") {
        const char* v = std::getenv(arg);
        std::printf("%s=%s\n", arg, v ? v : "(unset)");
        return 0;
    }
    if (mode == "cwd") {
        char buf[4096];
        std::printf("%s\n", ::getcwd(buf, sizeof(buf)));
        return 0;
    }
    if (mode == "fds") return list_fds();
    if (mode == "sleep") sleep_forever();
    if (mode == "tree") {
        spawn_sleepers(std::atoi(arg));
        sleep_forever();
    }
    if (mode == "tree-exit") {
        spawn_sleepers(std::atoi(arg));
        return 0;
    }
    if (mode == "ignore-term") {
        ::signal(SIGTERM, SIG_IGN);
        spawn_sleepers(std::atoi(arg));
        sleep_forever();
    }
    if (mode == "beat") return beat(arg);
    if (mode == "echo") return echo(arg);
    if (mode == "alloc") return alloc(size_t(std::atoi(arg)), arg2);
    if (mode == "forks") return forks(std::atoi(arg));
    if (mode == "escape") return escape(arg);
    if (mode == "subtree") return subtree();
    if (mode == "close-channel") {
        ::close(channel_fd(arg));
        sleep_forever();
    }
    if (mode == "runtime") return runtime();
    if (mode == "dev") return dev(arg);
    if (mode == "user-manager") return user_manager(argv[0]);
    if (mode == "traceable-exit") {
        ::prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY);
        std::printf("ready\n");
        std::fflush(stdout);
        wait_for_go(arg);
        return 0;
    }
    std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
    return 2;
}
