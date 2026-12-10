#include "connection.hpp"

#include <sys/socket.h>
#include <sys/stat.h>

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>

#include "davinci/process/hook.hpp"

namespace dv::vkhook {

namespace {

using process::display::FrameDone;
using process::display::Kind;

// The shared channel's fd, if the variable names a socket this process holds.
int shared_channel() {
    const char* value = std::getenv(process::hook::kChannelEnv);
    if (!value) return -1;
    int fd = -1;
    const char* end = value + std::strlen(value);
    if (std::from_chars(value, end, fd).ptr != end || fd < 0) return -1;
    struct stat st {};
    return ::fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode) ? fd : -1;
}

// Sends one packet with one fd, never blocking and never raising SIGPIPE.
bool send_with_fd(int socket, const void* packet, size_t size, int fd) {
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
    iovec iov{const_cast<void*>(packet), size};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return ::sendmsg(socket, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(size);
}

bool node_is_behind(int error) { return error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS; }

} // namespace

Connection& Connection::get() {
    static Connection* connection = new Connection; // never destroyed: other threads may present during exit
    return *connection;
}

bool Connection::open() {
    std::lock_guard lock(mutex_);
    if (!tried_) {
        tried_ = true;
        connect_locked();
    }
    return bool(fd_);
}

bool Connection::connect_locked() {
    int channel = shared_channel();
    if (channel < 0) return false;
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) != 0) return false;
    process::Fd mine(pair[0]), node(pair[1]);
    process::hook::Connect connect;
    if (!send_with_fd(channel, &connect, sizeof(connect), node.get())) return false;
    fd_ = std::move(mine);
    return true;
}

bool Connection::send(const process::display::Frame& frame, int buffer) {
    std::lock_guard lock(mutex_);
    if (!fd_) return false;
    if (send_with_fd(fd_.get(), &frame, sizeof(frame), buffer)) return true;
    if (!node_is_behind(errno)) close_locked();
    return false;
}

std::vector<uint64_t> Connection::returned() {
    std::lock_guard lock(mutex_);
    std::vector<uint64_t> sequences;
    while (fd_) {
        FrameDone done;
        ssize_t n = ::recv(fd_.get(), &done, sizeof(done), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) {
            close_locked();
            break;
        }
        if (size_t(n) == sizeof(done) && done.header.kind == Kind::FrameDone && done.header.size == sizeof(done)) {
            sequences.push_back(done.sequence);
        }
    }
    return sequences;
}

} // namespace dv::vkhook
