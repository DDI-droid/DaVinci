#include "davinci/process/start.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <climits>
#include <cstdint>
#include <cstring>

#include "davinci/process/launcher.hpp"

namespace dv::process {

namespace {

constexpr const char* kDevNull = "/dev/null";
constexpr uint64_t kGivePidfd = 0x1000, kIntoCgroup = 0x200000000;

// clone3's arguments as the kernel lays them out.
struct CloneArgs {
    uint64_t flags = 0;
    uint64_t pidfd = 0;
    uint64_t child_tid = 0;
    uint64_t parent_tid = 0;
    uint64_t exit_signal = 0;
    uint64_t stack = 0;
    uint64_t stack_size = 0;
    uint64_t tls = 0;
    uint64_t set_tid = 0;
    uint64_t set_tid_size = 0;
    uint64_t cgroup = 0;
};

std::vector<char*> pointers(const std::vector<std::string>& texts) {
    std::vector<char*> out;
    for (const std::string& t : texts) out.push_back(const_cast<char*>(t.c_str()));
    out.push_back(nullptr);
    return out;
}

[[noreturn]] void give_up(int report, const char* what, const char* which) {
    char number[16];
    char* end = std::to_chars(number, number + sizeof(number), errno).ptr;
    *end++ = ' ';
    const iovec parts[] = {{number, size_t(end - number)}, {const_cast<char*>(what), std::strlen(what)}, {const_cast<char*>(which), std::strlen(which)}};
    [[maybe_unused]] ssize_t n = ::writev(report, parts, 3);
    ::_exit(kLaunchFailedExit);
}

// In the new process, until it becomes the program: system calls only, since another thread of the node may have held any lock.
[[noreturn]] void become(const Start& s, char* const* argv, char* const* envp) {
    struct sigaction standard {};
    standard.sa_handler = SIG_DFL;
    for (int sig = 1; sig < NSIG; ++sig) ::sigaction(sig, &standard, nullptr);
    ::setsid();
    if (!s.cwd.empty() && ::chdir(s.cwd.c_str()) != 0) give_up(s.report, "cannot enter ", s.cwd.c_str());
    const int nothing = ::open(kDevNull, O_RDONLY);
    if (nothing < 0 || ::dup2(nothing, STDIN_FILENO) < 0) give_up(s.report, "cannot open ", kDevNull);
    for (const auto& [here, there] : s.fds)
        if (::dup2(here, there) < 0) give_up(s.report, "cannot place a file descriptor", "");
    if (::dup2(s.report, s.report_as) < 0) give_up(s.report, "cannot place the report pipe", "");
    ::syscall(SYS_close_range, unsigned(s.report_as) + 1, UINT_MAX, 0);
    sigset_t none;
    ::sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
    ::execve(argv[0], argv, envp);
    give_up(s.report_as, "cannot run ", argv[0]);
}

} // namespace

Started start(const Start& s) {
    const std::vector<char*> argv = pointers(s.args), envp = pointers(s.env);
    int pidfd = -1;
    CloneArgs args;
    args.flags = kGivePidfd | (s.cgroup >= 0 ? kIntoCgroup : 0);
    args.pidfd = uint64_t(reinterpret_cast<uintptr_t>(&pidfd));
    args.exit_signal = SIGCHLD;
    args.cgroup = s.cgroup >= 0 ? uint64_t(s.cgroup) : 0;

    // None of the node's signal handlers may run in the new process.
    sigset_t all, before;
    ::sigfillset(&all);
    ::pthread_sigmask(SIG_SETMASK, &all, &before);
    const long pid = ::syscall(SYS_clone3, &args, sizeof(args));
    if (pid == 0) become(s, argv.data(), envp.data());
    const int refused = errno;
    ::pthread_sigmask(SIG_SETMASK, &before, nullptr);
    errno = refused;
    return {pid_t(pid), Fd(pid > 0 ? pidfd : -1)};
}

} // namespace dv::process
