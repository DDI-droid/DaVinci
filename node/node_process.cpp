#include "node_process.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "davinci/base.hpp"
#include "davinci/process/supervisor.hpp"

namespace dv::node_process {

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// The first crash has no pause; crashes in a row have, doubling up to the longest. A board that ran that long starts anew.
constexpr milliseconds kFirstPause{500}, kLongestPause{10000};
// Past any pairing link.
constexpr size_t kLongestText = 512;
// What a shell adds to the signal that ended a program for its exit code.
constexpr int kEndedBySignal = 128;

// Whether a stop is asked for within the time given.
bool stop_asked(int stops, milliseconds within) {
    pollfd asked{stops, POLLIN, 0};
    signalfd_siginfo signal;
    return poll(&asked, 1, int(within.count())) > 0 && read(stops, &signal, sizeof(signal)) > 0;
}

// Hands on what the board process tells, and a stop to it, until it has ended; returns how it ended.
int watch(pid_t board, int told, int stops, bool& stopping, const std::function<void(const std::string&)>& heard) {
    for (;;) {
        pollfd ready[2] = {{told, POLLIN, 0}, {stops, POLLIN, 0}};
        poll(ready, 2, -1);
        if (ready[1].revents && stop_asked(stops, milliseconds(0))) {
            stopping = true;
            kill(board, SIGTERM);
        }
        if (!ready[0].revents) continue;
        char text[kLongestText];
        const ssize_t n = recv(told, text, sizeof(text), 0);
        if (n <= 0) break; // Its end is closed.
        heard(std::string(text, size_t(n)));
    }
    int status = 0;
    waitpid(board, &status, 0);
    return status;
}

} // namespace

int run(const std::function<int(const Tell&)>& board, const std::function<void(const std::string&)>& heard) {
    // The node process reads its stops one at a time, so none is lost between two board processes.
    sigset_t stop, before;
    sigemptyset(&stop);
    sigaddset(&stop, SIGINT);
    sigaddset(&stop, SIGTERM);
    // Under nohup SIGHUP is ignored, but a signalfd would still read it.
    struct sigaction hangup;
    sigaction(SIGHUP, nullptr, &hangup);
    if (hangup.sa_handler != SIG_IGN) sigaddset(&stop, SIGHUP);
    sigprocmask(SIG_BLOCK, &stop, &before);
    const int stops = signalfd(-1, &stop, SFD_CLOEXEC);
    DV_CHECK(stops >= 0, "node process: signalfd failed (%s)", std::strerror(errno));
    const pid_t node = getpid();

    for (milliseconds pause{0};;) {
        int channel[2];
        DV_CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel) == 0, "node process: socketpair failed (%s)", std::strerror(errno));
        const auto [told, tell] = channel;
        const Clock::time_point started = Clock::now();
        const pid_t pid = fork();
        DV_CHECK(pid >= 0, "node process: cannot start the board process (%s)", std::strerror(errno));
        if (pid == 0) {
            close(told);
            close(stops);
            // When its node process is killed, the board saves and stops, as nobody would look after it.
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (getppid() != node) raise(SIGTERM);
            sigprocmask(SIG_SETMASK, &before, nullptr);
            return board([to = tell](const std::string& text) { send(to, text.data(), text.size(), MSG_NOSIGNAL); });
        }
        close(tell);
        bool stopping = false;
        const int status = watch(pid, told, stops, stopping, heard);
        close(told);
        if (WIFEXITED(status)) return WEXITSTATUS(status);
        // Its programs run on in cgroups of their own.
        process::kill_trees_left_behind();
        if (stopping) return kEndedBySignal + WTERMSIG(status);

        if (Clock::now() - started >= kLongestPause) pause = milliseconds(0);
        std::fprintf(stderr, "the board process crashed (%s); starting it again from its save in %.1f s\n", strsignal(WTERMSIG(status)),
                     std::chrono::duration<double>(pause).count());
        if (stop_asked(stops, pause)) return 0;
        pause = std::clamp(2 * pause, kFirstPause, kLongestPause);
    }
}

} // namespace dv::node_process
