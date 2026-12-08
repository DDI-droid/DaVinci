// A child program the process tests launch; each mode exercises one supervision behaviour.
#include <dirent.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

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

[[noreturn]] void sleep_forever() {
    for (;;) ::pause();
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
    std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
    return 2;
}
