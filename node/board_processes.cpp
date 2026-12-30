#include "board_processes.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "davinci/net/quic/udp.hpp"

extern char** environ;

namespace dv::node_process {

namespace {

using std::chrono::milliseconds;

// The first crash has no pause; crashes in a row have, doubling up to the longest. A board that ran that long starts anew.
constexpr milliseconds kFirstPause{500}, kLongestPause{10000};
// What a shell adds to the signal that ended a program for its exit code.
constexpr int kEndedBySignal = 128;

// A board's own cgroup, given to it as systemd gives the node's, with the leaf its process moves into.
std::optional<process::Cgroup> group_for(std::uint64_t board) {
    const std::optional<std::string> own = process::Cgroup::of();
    if (!own) return std::nullopt;
    const std::optional<process::Cgroup> root = process::Cgroup::open(own->substr(0, own->rfind('/')));
    if (!root) return std::nullopt;
    char name[32];
    std::snprintf(name, sizeof(name), "board-%016" PRIx64, board);
    std::optional<process::Cgroup> group = root->child_or_make(name);
    if (!group || ::fsetxattr(group->dir_fd(), "user.delegate", "1", 1, 0) != 0 || !group->child_or_make(process::kNodeLeaf)) return std::nullopt;
    return group;
}

// Ends the programs of a board process that crashed, which run on in cgroups of their own.
void kill_programs(const std::optional<process::Cgroup>& group) {
    if (const auto apps = group ? group->child(process::kAppsGroup) : std::nullopt) apps->kill();
}

bool is_free(const std::string& host, std::uint16_t port) {
    sockaddr_storage address{};
    std::string error;
    return net::quic::parse_address(host + ":" + std::to_string(port), address) && net::quic::UdpSocket::open(address, {.gro = false}, &error);
}

} // namespace

BoardProcesses::BoardProcesses(std::vector<std::string> command, std::string host, std::uint16_t first_port)
    : command_(std::move(command)), host_(std::move(host)), first_port_(first_port), cgroup_(process::Supervisor::open({})) {}

const BoardProcesses::Process* BoardProcesses::listening(std::uint64_t board) const {
    const auto at = std::find_if(processes_.begin(), processes_.end(), [&](const Process& p) { return p.board == board; });
    return at != processes_.end() && at->listens ? &*at : nullptr;
}

std::uint16_t BoardProcesses::port(std::uint64_t board) const {
    const Process* p = listening(board);
    return p ? p->port : 0;
}

std::string BoardProcesses::outside(std::uint64_t board) const {
    const Process* p = listening(board);
    return p ? p->outside : std::string();
}

std::uint16_t BoardProcesses::free_port() const {
    const auto taken = [this](std::uint16_t port) {
        return std::any_of(processes_.begin(), processes_.end(), [&](const Process& p) { return p.port == port; }) || !is_free(host_, port);
    };
    std::uint16_t port = first_port_;
    while (port && taken(port)) ++port;
    return port;
}

void BoardProcesses::open(std::uint64_t board, const std::string& folder) {
    if (std::any_of(processes_.begin(), processes_.end(), [&](const Process& p) { return p.board == board; })) return;
    Process p;
    p.board = board;
    p.folder = folder;
    p.port = free_port();
    if (cgroup_) p.group = group_for(board);
    processes_.push_back(std::move(p));
}

// A program of its own, as the network's threads make it unsafe to go on in a fork of this one.
bool BoardProcesses::start(Process& p) {
    const auto cannot = [&](int error) {
        std::fprintf(stderr, "cannot start the board process with the board in %s: %s\n", p.folder.c_str(), std::strerror(error));
        return false;
    };
    int channel[2];
    // With O_DIRECT each read gives what one write put in.
    if (::pipe2(channel, O_CLOEXEC | O_NONBLOCK | O_DIRECT) != 0) return cannot(errno);
    // Open in this one program that is started.
    ::fcntl(channel[1], F_SETFD, 0);
    std::vector<std::string> args = command_;
    args.insert(args.end(), {"--board", p.folder, "--port", std::to_string(p.port), "--tell", std::to_string(channel[1])});
    if (p.group) args.insert(args.end(), {"--cgroup", p.group->path() + "/" + process::kNodeLeaf});
    if (!upnp_root_url_.empty()) args.insert(args.end(), {"--upnp-root-url", upnp_root_url_});
    std::vector<char*> argv;
    for (std::string& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    const int failed = ::posix_spawn(&p.pid, argv[0], nullptr, nullptr, argv.data(), environ);
    ::close(channel[1]);
    if (failed) {
        ::close(channel[0]);
        return cannot(failed);
    }
    p.told = channel[0];
    p.starts = Clock::now();
    return true;
}

void BoardProcesses::crashed(Process& p, int status) {
    p.pid = 0;
    p.listens = false;
    kill_programs(p.group);
    if (Clock::now() - p.starts >= kLongestPause) p.pause = milliseconds(0);
    std::fprintf(stderr, "the board process crashed (%s) with the board in %s; starting it again from its save in %.1f s\n", ::strsignal(WTERMSIG(status)),
                 p.folder.c_str(), std::chrono::duration<double>(p.pause).count());
    p.starts = Clock::now() + p.pause;
    p.pause = std::clamp(2 * p.pause, kFirstPause, kLongestPause);
}

std::vector<BoardProcesses::Ended> BoardProcesses::poll() {
    std::vector<Ended> ended;
    for (auto at = processes_.begin(); at != processes_.end();) {
        Process& p = *at++;
        if (!p.pid) {
            if (Clock::now() < p.starts || start(p)) continue;
            ended.push_back({p.board, EXIT_FAILURE});
            at = processes_.erase(at - 1);
            continue;
        }
        char text[64];
        for (ssize_t n; (n = ::read(p.told, text, sizeof(text))) > 0;) {
            const std::string told(text, std::size_t(n)), port = told.substr(0, told.find(' '));
            p.port = std::uint16_t(std::stoi(port));
            p.outside = told.substr(std::min(port.size() + 1, told.size()));
            p.listens = true;
        }
        int status = 0;
        if (::waitpid(p.pid, &status, WNOHANG) != p.pid) continue;
        ::close(p.told);
        if (WIFSIGNALED(status)) {
            crashed(p, status);
            continue;
        }
        ended.push_back({p.board, WEXITSTATUS(status)});
        at = processes_.erase(at - 1);
    }
    return ended;
}

int BoardProcesses::stop() {
    for (const Process& p : processes_)
        if (p.pid) ::kill(p.pid, SIGTERM);
    int code = 0;
    for (Process& p : processes_) {
        int status = 0;
        if (!p.pid || ::waitpid(p.pid, &status, 0) != p.pid) continue;
        if (WIFSIGNALED(status)) kill_programs(p.group);
        if (status) code = WIFSIGNALED(status) ? kEndedBySignal + WTERMSIG(status) : WEXITSTATUS(status);
    }
    processes_.clear();
    return code;
}

} // namespace dv::node_process
