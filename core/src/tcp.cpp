#include "davinci/tcp.hpp"

#include "davinci/session.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>

namespace dv::sync {

namespace {

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

// Sockets close on exec, so neither the agent process nor an app the node starts holds the node's links.
int open_socket(int family, int type, int protocol) {
#if defined(SOCK_CLOEXEC)
    return ::socket(family, type | SOCK_CLOEXEC, protocol);
#else
    int fd = ::socket(family, type, protocol);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
#endif
}

int accept_socket(int listener) {
#if defined(__linux__)
    return ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
#else
    int fd = ::accept(listener, nullptr, nullptr);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
#endif
}

// The kernel holds at most this much unsent before the socket stops polling writable.
constexpr int kNotSentLowat = 64 << 10;
constexpr size_t kRecvChunk = size_t(64) << 10;
// Connections the kernel queues before the node accepts them.
constexpr int kListenBacklog = 16;

// Bytes the kernel holds that have not gone out yet: exact on Linux; elsewhere, writable means under the low mark.
size_t kernel_unsent(int fd) {
#if defined(SIOCOUTQNSD)
    int n = 0;
    if (ioctl(fd, SIOCOUTQNSD, &n) == 0 && n > 0) return size_t(n);
    return 0;
#else
    pollfd p{fd, POLLOUT, 0};
    return poll(&p, 1, 0) == 1 && (p.revents & POLLOUT) ? 0 : size_t(kNotSentLowat);
#endif
}

void configure(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#if defined(TCP_NOTSENT_LOWAT)
    setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &kNotSentLowat, sizeof(kNotSentLowat));
#endif
#if defined(SO_NOSIGPIPE)
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

// One thread may receive while another sends; the descriptor stays open until the link is destroyed.
class TcpLink : public Link {
public:
    explicit TcpLink(int fd) : fd_(fd) { configure(fd_); }
    ~TcpLink() override {
        close();
        ::close(fd_);
    }

    bool send(const std::byte* p, size_t n) override {
        std::lock_guard<std::mutex> g(send_mu_);
        if (!open_) return false;
        if (pending_.size() - head_ + n > max_unsent_) {
            shut_locked();
            return false;
        }
        pending_.insert(pending_.end(), p, p + n);
        drain_locked();
        return open_;
    }
    void recv(std::vector<std::byte>& into) override { recv_upto(into, SIZE_MAX); }
    void recv_upto(std::vector<std::byte>& into, size_t most) override {
        if (!open_) return;
        {
            std::lock_guard<std::mutex> g(send_mu_);
            drain_locked();
        }
        std::byte buf[kRecvChunk];
        for (size_t read = 0; open_ && read < most;) {
            ssize_t got = ::recv(fd_, buf, std::min(sizeof(buf), most - read), 0);
            if (got > 0) {
                into.insert(into.end(), buf, buf + got);
                read += size_t(got);
                continue;
            }
            if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) close();
            break;
        }
    }
    bool up() const override { return open_; }
    size_t unsent() const override {
        std::lock_guard<std::mutex> g(send_mu_);
        return pending_.size() - head_ + (open_ ? kernel_unsent(fd_) : 0);
    }
    void close() override {
        std::lock_guard<std::mutex> g(send_mu_);
        shut_locked();
    }
    int fd() const override { return fd_; }
    void limit(size_t max_unsent) override { max_unsent_ = max_unsent; }

private:
    void shut_locked() {
        if (open_.exchange(false)) ::shutdown(fd_, SHUT_RDWR);
        pending_.clear();
        head_ = 0;
    }
    void drain_locked() {
        while (open_ && head_ < pending_.size()) {
            ssize_t put = ::send(fd_, pending_.data() + head_, pending_.size() - head_, kSendFlags);
            if (put > 0) {
                head_ += size_t(put);
                continue;
            }
            if (put < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
            shut_locked();
            return;
        }
        if (head_ == pending_.size()) {
            pending_.clear();
            head_ = 0;
        } else if (head_ > pending_.size() / 2) {
            pending_.erase(pending_.begin(), pending_.begin() + long(head_));
            head_ = 0;
        }
    }

    const int fd_;
    std::atomic<bool> open_{true};
    mutable std::mutex send_mu_;
    std::vector<std::byte> pending_;
    size_t head_ = 0;
    std::atomic<size_t> max_unsent_{Timing{}.max_unsent};
};

bool connect_within(int fd, const sockaddr* addr, socklen_t len, int timeout_ms) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    if (::connect(fd, addr, len) == 0) return true;
    if (errno != EINPROGRESS) return false;
    pollfd p{fd, POLLOUT, 0};
    if (poll(&p, 1, timeout_ms) != 1) return false;
    int err = 0;
    socklen_t n = sizeof(err);
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &n) == 0 && err == 0;
}

} // namespace

std::unique_ptr<Link> tcp_connect(const std::string& host, uint16_t port, int timeout_ms) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return nullptr;
    int fd = -1;
    for (addrinfo* a = res; a; a = a->ai_next) {
        fd = open_socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (connect_within(fd, a->ai_addr, a->ai_addrlen, timeout_ms)) break;
        ::close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return nullptr;
    return std::make_unique<TcpLink>(fd);
}

std::unique_ptr<TcpListener> TcpListener::listen(uint16_t port, bool loopback_only) {
    int fd = open_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nullptr;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, kListenBacklog) != 0) {
        ::close(fd);
        return nullptr;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    socklen_t len = sizeof(addr);
    getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    auto l = std::unique_ptr<TcpListener>(new TcpListener());
    l->fd_ = fd;
    l->port_ = ntohs(addr.sin_port);
    return l;
}

TcpListener::~TcpListener() {
    if (fd_ >= 0) ::close(fd_);
}

std::unique_ptr<Link> TcpListener::accept() {
    int fd = accept_socket(fd_);
    if (fd < 0) return nullptr;
    return std::make_unique<TcpLink>(fd);
}

} // namespace dv::sync
