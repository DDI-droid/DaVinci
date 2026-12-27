#include "compiler/child.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>

namespace dv::compiler {

namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

// What this process has open is its parent's: a connection closed there must not stay open here.
void close_all_but(int kept) {
    const int nothing = open("/dev/null", O_RDWR | O_CLOEXEC);
    for (int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) dup2(nothing, fd);
    std::vector<int> files;
    for (const auto& file : std::filesystem::directory_iterator("/proc/self/fd")) files.push_back(std::stoi(file.path().filename().string()));
    for (int fd : files)
        if (fd > STDERR_FILENO && fd != kept) close(fd);
}

void write_all(int fd, std::span<const std::byte> bytes) {
    while (!bytes.empty()) {
        const ssize_t n = write(fd, bytes.data(), bytes.size());
        if (n > 0) bytes = bytes.subspan(size_t(n));
        else if (errno != EINTR) return;
    }
}

// Everything the other end writes until it closes; false if that takes longer than `limit`.
bool read_all(int fd, milliseconds limit, std::vector<std::byte>& bytes) {
    constexpr size_t kChunk = size_t(64) << 10;
    const auto end = steady_clock::now() + limit;
    for (;;) {
        const auto left = std::chrono::ceil<milliseconds>(end - steady_clock::now());
        pollfd ready{fd, POLLIN, 0};
        const int said = poll(&ready, 1, int(std::max(left, milliseconds(0)).count()));
        if (said == 0) return false;
        if (said < 0) continue;
        const size_t have = bytes.size();
        bytes.resize(have + kChunk);
        const ssize_t n = read(fd, bytes.data() + have, kChunk);
        bytes.resize(have + size_t(std::max<ssize_t>(n, 0)));
        if (n == 0) return true;
    }
}

// The forked process: it does the work, answers and ends. What it throws ends it too, or it would go on beside its parent.
[[noreturn]] void run_in_child(pid_t parent, int out, const std::function<void(const Child::Answer&)>& work) noexcept {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent) _exit(1);
    // A dump of all it shares with its parent would hold up the news of a crash by seconds.
    prctl(PR_SET_DUMPABLE, 0);
    close_all_but(out);
    work([&](std::span<const std::byte> answer) {
        write_all(out, answer);
        // This process's memory takes a while to go, and the parent need not wait for that.
        close(out);
        _exit(0);
    });
    _exit(1);
}

} // namespace

Child::~Child() {
    if (pid_) kill(pid_, SIGKILL);
    wait();
}

int Child::wait() {
    int status = 0;
    if (pid_) waitpid(pid_, &status, 0);
    pid_ = 0;
    return status;
}

std::vector<std::byte> Child::run(milliseconds deadline, const std::function<void(const Answer&)>& work, std::string* problem) {
    // The one before has answered, and is gone or ending by itself.
    wait();
    const pid_t parent = getpid();
    int ends[2] = {-1, -1};
    const pid_t child = pipe2(ends, O_CLOEXEC) == 0 ? fork() : -1;
    if (child < 0) {
        *problem = std::string("no process to compile in: ") + std::strerror(errno) + "\n";
        close(ends[0]);
        close(ends[1]);
        return {};
    }
    if (child == 0) run_in_child(parent, ends[1], work);
    pid_ = child;
    close(ends[1]);
    std::vector<std::byte> answer;
    if (!read_all(ends[0], deadline, answer)) {
        kill(pid_, SIGKILL);
        answer.clear();
        *problem = "the compiler ran past the compile deadline of " + std::to_string(deadline.count()) + " ms and was ended\n";
    } else if (answer.empty()) {
        const int status = wait();
        *problem = std::string("the compiler crashed on this code (") + (WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "it gave up") + ")\n";
    }
    close(ends[0]);
    return answer;
}

} // namespace dv::compiler
