// Nothing the core opens reaches a program the node starts: sockets, links, pipes, saves and the arena close on exec.
#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <map>
#include <set>
#include <thread>

#include "davinci/tcp.hpp"
#include "session_rig.hpp"

namespace {

std::set<int> fds_in(const std::string& dir) {
    std::set<int> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    int own = dirfd(d);
    while (dirent* e = readdir(d))
        if (e->d_name[0] != '.' && std::atoi(e->d_name) != own) out.insert(std::atoi(e->d_name));
    closedir(d);
    return out;
}

std::string target_of(const std::string& link) {
    char target[512] = {};
    ssize_t n = readlink(link.c_str(), target, sizeof(target) - 1);
    return n > 0 ? std::string(target, size_t(n)) : "?";
}

// The descriptors a program exec'd from here holds and what each names, read once it echoes a byte, so its exec has finished closing.
std::map<int, std::string> inherited() {
    int in[2], out[2];
    REQUIRE(::pipe2(in, O_CLOEXEC) == 0);
    REQUIRE(::pipe2(out, O_CLOEXEC) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        execl("/bin/cat", "cat", nullptr);
        _exit(127);
    }
    ::close(in[0]);
    ::close(out[1]);
    char ping = 'x', echoed = 0;
    REQUIRE(::write(in[1], &ping, 1) == 1);
    REQUIRE(::read(out[0], &echoed, 1) == 1);
    std::string dir = "/proc/" + std::to_string(pid) + "/fd";
    std::map<int, std::string> fds;
    for (int fd : fds_in(dir)) fds[fd] = target_of(dir + "/" + std::to_string(fd));
    ::close(in[1]);
    ::close(out[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return fds;
}

} // namespace

TEST_CASE("descriptors: what the node and an iPad open, listener, links, wake pipe, saves and session file included, closes on exec") {
    std::set<int> before = fds_in("/proc/self/fd");
    TempDir dir;
    auto node = test_world(0, size_t(1) << 30);
    save::Saver saver(*node, dir.path + "/n", 1);
    Server server(*node, 1, Timing{});
    auto listener = TcpListener::listen(0, true);
    REQUIRE(listener);
    auto pad = test_world(0, size_t(1) << 30);
    Client client(*pad, 5, Timing{}, dir.path + "/c");
    client.connect(tcp_connect("127.0.0.1", listener->port()));
    std::unique_ptr<sync::Link> accepted;
    for (int i = 0; i < 2000 && !accepted; ++i) {
        accepted = listener->accept();
        if (!accepted) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(accepted);
    server.attach(std::move(accepted));
    for (int i = 0; i < 200 && !client.joined(); ++i) {
        node->step();
        pad->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(client.joined());
    std::set<int> opened;
    for (int fd : fds_in("/proc/self/fd"))
        if (!before.count(fd)) opened.insert(fd);
    REQUIRE(opened.size() >= 4);
    for (int fd : opened)
        CHECK_MESSAGE((fcntl(fd, F_GETFD) & FD_CLOEXEC), "descriptor " << fd << " (" << target_of("/proc/self/fd/" + std::to_string(fd)) << ") stays open across exec");
    saver.flush();
    client.flush_storage();
    std::map<int, std::string> child = inherited();
    for (int fd : opened) CHECK_MESSAGE(!child.count(fd), "an exec'd program holds descriptor " << fd << " (" << child[fd] << ")");
}
#endif
