#include "davinci/tcp.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace dv::sync {

namespace {

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

void configure(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#if defined(SO_NOSIGPIPE)
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

// Bytes the kernel would not take yet wait in `pending_` and go out on the next send or recv.
class TcpLink : public Link {
public:
    explicit TcpLink(int fd) : fd_(fd) { configure(fd_); }
    ~TcpLink() override { close(); }

    bool send(const std::byte* p, size_t n) override {
        if (fd_ < 0) return false;
        pending_.insert(pending_.end(), p, p + n);
        drain();
        return fd_ >= 0;
    }
    void recv(std::vector<std::byte>& into) override {
        if (fd_ < 0) return;
        drain();
        std::byte buf[65536];
        while (fd_ >= 0) {
            ssize_t got = ::recv(fd_, buf, sizeof(buf), 0);
            if (got > 0) {
                into.insert(into.end(), buf, buf + got);
                continue;
            }
            if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) close();
            break;
        }
    }
    bool up() const override { return fd_ >= 0; }
    void close() override {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        pending_.clear();
    }

private:
    void drain() {
        size_t off = 0;
        while (fd_ >= 0 && off < pending_.size()) {
            ssize_t put = ::send(fd_, pending_.data() + off, pending_.size() - off, kSendFlags);
            if (put > 0) {
                off += size_t(put);
                continue;
            }
            if (put < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
            close();
            return;
        }
        pending_.erase(pending_.begin(), pending_.begin() + long(off));
    }

    int fd_;
    std::vector<std::byte> pending_;
};

} // namespace

std::unique_ptr<Link> tcp_connect(const std::string& host, uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0) return nullptr;
    int fd = -1;
    for (addrinfo* a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return nullptr;
    return std::make_unique<TcpLink>(fd);
}

std::unique_ptr<TcpListener> TcpListener::listen(uint16_t port, bool loopback_only) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nullptr;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 16) != 0) {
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
    int fd = ::accept(fd_, nullptr, nullptr);
    if (fd < 0) return nullptr;
    return std::make_unique<TcpLink>(fd);
}

} // namespace dv::sync
