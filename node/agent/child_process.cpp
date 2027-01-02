#include "agent/child_process.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string_view>

extern char** environ;

namespace dv::code_process {

namespace {

// Handed descriptors are first copied above this, so moving one into place never overwrites another.
constexpr int kStagingFd = 64;
std::mutex hidden_mutex;
std::set<std::string> hidden_names;

} // namespace

void ChildProcess::hide_environment(const std::string& name) {
    if (name.empty()) return;
    std::lock_guard lock(hidden_mutex);
    hidden_names.insert(name);
}

std::string exit_text(int status) {
    char buf[128];
    if (WIFSIGNALED(status)) std::snprintf(buf, sizeof(buf), "killed by signal %d (%s)", WTERMSIG(status), strsignal(WTERMSIG(status)));
    else if (WIFEXITED(status)) std::snprintf(buf, sizeof(buf), "exited with status %d", WEXITSTATUS(status));
    else std::snprintf(buf, sizeof(buf), "ended with status %#x", status);
    return buf;
}

std::unique_ptr<ChildProcess> ChildProcess::start(std::vector<std::string> command, std::span<const int> files, std::string* error) {
    int ends[2];
    DV_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0, "%s: socketpair failed (%s)", command[0].c_str(), std::strerror(errno));
    std::vector<int> handed(files.begin(), files.end());
    handed.push_back(ends[1]);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (size_t i = 0; i < handed.size(); ++i) {
        handed[i] = fcntl(handed[i], F_DUPFD_CLOEXEC, kStagingFd);
        DV_CHECK(handed[i] >= 0, "%s: cannot copy a descriptor (%s)", command[0].c_str(), std::strerror(errno));
        posix_spawn_file_actions_adddup2(&actions, handed[i], kFirstFd + int(i));
    }
    // Nothing else the node has open, such as its iPad listener and links, reaches agent code.
    posix_spawn_file_actions_addclosefrom_np(&actions, kFirstFd + int(handed.size()));
    std::vector<char*> argv;
    for (std::string& a : command) argv.push_back(a.data());
    argv.push_back(nullptr);

    std::set<std::string> hidden;
    {
        std::lock_guard lock(hidden_mutex);
        hidden = hidden_names;
    }
    for (const char* source : {"DV_CLAUDE_KEY_ENVIRONMENT", "DV_OPENAI_KEY_ENVIRONMENT", "DV_MODEL_KEY_ENVIRONMENT"}) {
        if (const char* name = std::getenv(source); name && *name) hidden.insert(name);
        hidden.insert(source);
    }
    hidden.insert("DV_CLAUDE_KEY_FILE");
    hidden.insert("DV_OPENAI_KEY_FILE");
    hidden.insert("DV_MODEL_KEY_FILE");
    std::vector<char*> environment;
    for (char** entry = environ; *entry; ++entry) {
        const std::string_view value(*entry);
        if (!hidden.contains(std::string(value.substr(0, value.find('='))))) environment.push_back(*entry);
    }
    environment.push_back(nullptr);
    std::unique_ptr<ChildProcess> child(new ChildProcess);
    child->socket_ = ends[0];
    const int failed = posix_spawn(&child->pid_, argv[0], &actions, nullptr, argv.data(), environment.data());
    posix_spawn_file_actions_destroy(&actions);
    for (int fd : handed) close(fd);
    close(ends[1]);
    if (failed) {
        child->pid_ = 0;
        *error = "cannot start " + command[0] + ": " + std::strerror(failed);
        return nullptr;
    }
    child->pidfd_ = int(syscall(SYS_pidfd_open, child->pid_, 0));
    DV_CHECK(child->pidfd_ >= 0, "%s: pidfd_open failed (%s)", command[0].c_str(), std::strerror(errno));
    return child;
}

ChildProcess::~ChildProcess() {
    if (pid_) end();
    if (pidfd_ >= 0) close(pidfd_);
    close(socket_);
}

bool ChildProcess::alive() const {
    pollfd p{pidfd_, POLLIN, 0};
    return ::poll(&p, 1, 0) == 0;
}

int ChildProcess::end() {
    int status = 0;
    kill(pid_, SIGKILL);
    waitpid(pid_, &status, 0);
    pid_ = 0;
    return status;
}

void ChildProcess::send(Msg kind, std::span<const std::byte> body) {
    writer_.add(uint32_t(kind), body);
    writer_.flush(socket_);
}

void Restarts::ended(Clock::time_point started) {
    const Clock::time_point now = Clock::now();
    if (now - started >= settings_.healthy) in_a_row_ = 0;
    std::chrono::milliseconds pause = in_a_row_ ? settings_.again : std::chrono::milliseconds(0);
    for (uint32_t i = 1; i < in_a_row_ && pause < settings_.most; ++i) pause *= 2;
    at_ = now + std::min(pause, settings_.most);
    ++in_a_row_;
}

} // namespace dv::code_process
