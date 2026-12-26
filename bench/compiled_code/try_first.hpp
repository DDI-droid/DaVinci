#pragma once
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>

#include "code.hpp"

// Compiling in a forked child: an error, or a crash of the compiler itself, stays there.
namespace code {

inline uint32_t thread_count() {
    uint32_t n = 0;
    for ([[maybe_unused]] const auto& thread : std::filesystem::directory_iterator("/proc/self/task")) ++n;
    return n;
}

// The process's connections belong to the parent: one it closes must not stay open here.
inline void close_all_but(int kept) {
    std::vector<int> open;
    for (const auto& file : std::filesystem::directory_iterator("/proc/self/fd")) open.push_back(std::stoi(file.path().filename().string()));
    for (int fd : open)
        if (fd > STDERR_FILENO && fd != kept) close(fd);
}

class TryFirst {
public:
    TryFirst(int deadline_ms, bool keep_files) : deadline_ms_(deadline_ms), keep_files_(keep_files) {}

    // What `compile` answers in a child of this process, or why there is no answer; it may also answer early, from inside Clang.
    template <class F> CompiledCode run(uint32_t number, F&& compile) {
        // The child before this one is gone or ending by itself.
        if (child_) waitpid(child_, nullptr, 0);
        int ends[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) fail("no socket");
        const uint32_t threads = thread_count();
        child_ = fork();
        if (child_ < 0) fail("cannot fork");
        if (child_ == 0) {
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (!keep_files_) close_all_but(ends[1]);
            auto answer = [&](const CompiledCode& c) {
                Writer w;
                put_with_names(w, c);
                dv::board_process::send_frame(ends[1], kCompile, w.buf());
                _exit(0);
            };
            answer(compile(answer));
        }
        close(ends[1]);
        pollfd answered{ends[0], POLLIN, 0};
        const bool late = poll(&answered, 1, deadline_ms_) == 0;
        if (late) kill(child_, SIGKILL);
        dv::board_process::Frame f;
        CompiledCode c;
        if (dv::board_process::recv_frame(ends[0], f)) {
            Reader r(f.body);
            c = get_with_names(r);
        } else {
            c.diagnostics = late ? "the compiler didn't finish within " + std::to_string(deadline_ms_) + " ms\n" : how_it_died();
        }
        close(ends[0]);
        c.number = number;
        c.threads = threads;
        c.damaged = false;
        return c;
    }

private:
    std::string how_it_died() {
        int status = 0;
        waitpid(child_, &status, 0);
        child_ = 0;
        return std::string("the compiler crashed on this code (") + (WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "it gave up") + ")\n";
    }

    int deadline_ms_;
    bool keep_files_;
    pid_t child_ = 0;
};

} // namespace code
