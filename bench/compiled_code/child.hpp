#pragma once
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <filesystem>
#include <stdexcept>

#include "code.hpp"

// Starting and speaking to the process that compiles and the one that runs.
namespace code {

using dv::board_process::Frame;
using dv::board_process::recv_frame;
using dv::board_process::send_frame;

inline std::string beside(const char* name) { return (std::filesystem::read_symlink("/proc/self/exe").parent_path() / name).string(); }

// Another process of this machine, spoken to over a socket; speaking to it throws when it died.
class Child {
public:
    Child(std::string program, std::vector<std::string> args, int world) : name_(program) {
        int ends[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) fail("no socket");
        int control = fcntl(ends[1], F_DUPFD_CLOEXEC, 100);
        close(ends[1]);
        socket_ = ends[0];
        posix_spawn_file_actions_t files;
        posix_spawn_file_actions_init(&files);
        posix_spawn_file_actions_adddup2(&files, control, kSocketFd);
        int handed = world < 0 ? -1 : fcntl(world, F_DUPFD_CLOEXEC, 100);
        if (handed >= 0) posix_spawn_file_actions_adddup2(&files, handed, kSharedFd);
        std::vector<char*> argv = {program.data()};
        for (std::string& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        started_ = now_ns();
        if (posix_spawn(&pid_, program.c_str(), &files, nullptr, argv.data(), environ) != 0) fail("cannot start " + program);
        close(control);
        if (handed >= 0) close(handed);
        Frame ready = receive();
        Reader r(ready.body);
        at_start_ = r.get<Memory>();
        ready_ = r.u64();
    }
    // Asking for something throws when the answer takes longer.
    void give_up_after(int seconds) {
        timeval limit{seconds, 0};
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    }
    ~Child() {
        close(socket_);
        if (!pid_) return;
        kill(pid_, SIGKILL);
        waitpid(pid_, nullptr, 0);
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    Frame ask(uint32_t kind, const Writer& w = {}) {
        send_frame(socket_, kind, w.buf());
        return receive();
    }
    Memory memory() {
        Frame f = ask(kMemory);
        return Reader(f.body).get<Memory>();
    }
    pid_t pid() const { return pid_; }
    uint64_t started() const { return started_; }
    uint64_t ready() const { return ready_; }
    Memory at_start() const { return at_start_; }

private:
    Frame receive() {
        Frame f;
        errno = 0;
        if (recv_frame(socket_, f)) return f;
        if (errno == EAGAIN) throw std::runtime_error("no answer in time");
        int status = 0;
        waitpid(pid_, &status, 0);
        pid_ = 0;
        throw std::runtime_error(name_ + " died: " + (WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "exit " + std::to_string(WEXITSTATUS(status))));
    }

    std::string name_;
    int socket_ = -1;
    pid_t pid_ = 0;
    uint64_t started_ = 0, ready_ = 0;
    Memory at_start_;
};

// Loaded for itself only, so its symbols are nobody else's: a loader, today's engine, or a snippet's own library.
inline bool loaded_apart(std::string_view path) { return path.starts_with("/proc/") || path.find("/libdv_") != std::string_view::npos; }

// The files whose symbols agents' code may use: the program that runs it, and the system libraries, which this process uses too.
inline std::vector<std::string> exporting_files(const std::string& program) {
    std::vector<std::string> files = {program};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* out) {
            std::string_view path = info->dlpi_name ? info->dlpi_name : "";
            if (path.starts_with("/") && !loaded_apart(path)) static_cast<std::vector<std::string>*>(out)->emplace_back(path);
            return 0;
        },
        &files);
    return files;
}

inline std::vector<std::string> compiler_args(const std::string& program, bool object, bool library, const std::string& carry,
                                              const std::vector<std::string>& other_machine = {}) {
    std::vector<std::string> args;
    if (!carry.empty()) args.push_back(carry);
    if (object) args.push_back("--object");
    if (library) args.push_back("--library");
    // ORC's linker has no thread-local storage of its own without LLVM's runtime library; today's JIT asks for the same.
    if (!library) args.insert(args.end(), {"--clang", "-femulated-tls"});
    if (other_machine.empty())
        for (const std::string& f : exporting_files(program)) args.insert(args.end(), {"--exports", f});
    else args.push_back("--other-machine");
    for (const std::string& a : other_machine) args.insert(args.end(), {"--clang", a});
    return args;
}

} // namespace code
