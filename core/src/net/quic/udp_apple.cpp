#define __APPLE_USE_RFC_3542 // IPV6_RECVPKTINFO and IPV6_DONTFRAG as RFC 3542 defines them.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "davinci/net/quic/udp.hpp"

namespace dv::net::quic {

namespace {

constexpr std::size_t kBatch = 16; // Datagrams a receive call stands for, as one recvmmsg batch does on Linux.
constexpr std::size_t kControlBytes = 256;
constexpr std::size_t kPlainBuffer = 2048;

void set_option(int fd, int level, int name, int value) { ::setsockopt(fd, level, name, &value, sizeof(value)); }

std::string describe(const char* what) { return std::string(what) + ": " + std::strerror(errno); }

// The largest buffer the system takes up to the size asked: Apple refuses a size over its limit (kern.ipc.maxsockbuf) where Linux grants less.
std::size_t grant_buffer(int fd, int name, std::size_t asked) {
    const int wanted = static_cast<int>(asked);
    if (::setsockopt(fd, SOL_SOCKET, name, &wanted, sizeof(wanted)) != 0) {
        int low = 0;
        socklen_t length = sizeof(low);
        ::getsockopt(fd, SOL_SOCKET, name, &low, &length);
        int high = wanted;
        while (high - low > 4096) { // Only a size taken changes the buffer, so it ends at low.
            const int middle = low + (high - low) / 2;
            if (::setsockopt(fd, SOL_SOCKET, name, &middle, sizeof(middle)) == 0) low = middle;
            else high = middle;
        }
    }
    int granted = 0;
    socklen_t length = sizeof(granted);
    ::getsockopt(fd, SOL_SOCKET, name, &granted, &length); // Apple reports what it granted, not twice that as Linux does.
    return static_cast<std::size_t>(granted);
}

} // namespace

std::unique_ptr<UdpSocket> UdpSocket::open(const sockaddr_storage& bind_to, const UdpOptions& options, std::string* error) {
    const int family = bind_to.ss_family;
    const int fd = ::socket(family, SOCK_DGRAM, 0);
    if (fd < 0) {
        if (error) *error = describe("socket");
        return nullptr;
    }
    std::unique_ptr<UdpSocket> socket(new UdpSocket());
    socket->fd_ = fd;
    socket->family_ = family;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    // Don't fragment: a packet too big for the path is dropped whole, so picoquic's path MTU discovery sees it lost.
    if (family == AF_INET6) {
        set_option(fd, IPPROTO_IPV6, IPV6_V6ONLY, 1);
        set_option(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1);
        set_option(fd, IPPROTO_IPV6, IPV6_DONTFRAG, 1);
    } else {
        set_option(fd, IPPROTO_IP, IP_PKTINFO, 1);
        set_option(fd, IPPROTO_IP, IP_DONTFRAG, 1);
    }
    socket->receive_buffer_bytes_ = grant_buffer(fd, SO_RCVBUF, asked_buffer_bytes(options.receive_buffer_bytes));
    socket->send_buffer_bytes_ = grant_buffer(fd, SO_SNDBUF, asked_buffer_bytes(options.send_buffer_bytes));
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&bind_to), static_cast<socklen_t>(address_size(bind_to))) != 0) {
        if (error) *error = describe("bind");
        return nullptr;
    }
    socklen_t name_length = sizeof(socket->local_);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&socket->local_), &name_length);
    socket->port_ = ntohs(family == AF_INET ? reinterpret_cast<sockaddr_in*>(&socket->local_)->sin_port
                                            : reinterpret_cast<sockaddr_in6*>(&socket->local_)->sin6_port);
    socket->local_text_ = format_address(socket->local_);
    socket->receive_storage_.resize(kPlainBuffer);
    return socket;
}

std::size_t UdpSocket::receive(Handler handler, void* context, std::size_t max_calls) {
    std::size_t total = 0;
    alignas(cmsghdr) char control[kControlBytes];
    for (std::size_t read = 0; read < max_calls * kBatch; ++read) {
        UdpDatagram datagram;
        iovec vector{receive_storage_.data(), receive_storage_.size()};
        msghdr header{};
        header.msg_name = &datagram.peer;
        header.msg_namelen = sizeof(datagram.peer);
        header.msg_iov = &vector;
        header.msg_iovlen = 1;
        header.msg_control = control;
        header.msg_controllen = sizeof(control);
        const ssize_t length = ::recvmsg(fd_, &header, 0);
        ++counters_.receive_calls;
        if (length < 0) break;
        if (length == 0) continue;
        datagram.local = local_;
        for (cmsghdr* c = CMSG_FIRSTHDR(&header); c != nullptr; c = CMSG_NXTHDR(&header, c)) {
            if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
                in_pktinfo info;
                std::memcpy(&info, CMSG_DATA(c), sizeof(info));
                reinterpret_cast<sockaddr_in*>(&datagram.local)->sin_addr = info.ipi_addr;
            } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
                in6_pktinfo info;
                std::memcpy(&info, CMSG_DATA(c), sizeof(info));
                reinterpret_cast<sockaddr_in6*>(&datagram.local)->sin6_addr = info.ipi6_addr;
            }
        }
        datagram.data = receive_storage_.data();
        datagram.size = static_cast<std::size_t>(length);
        counters_.bytes_received += datagram.size;
        ++counters_.datagrams_received;
        ++total;
        handler(context, datagram);
    }
    return total;
}

// Apple reports no network errors to a socket that is not connected, so there is no queue to read.
std::size_t UdpSocket::receive_errors(ErrorHandler, void*) { return 0; }

UdpSend UdpSocket::send(const std::uint8_t* data, std::size_t size, std::size_t segment, const sockaddr_storage& peer, const sockaddr_storage& source,
                        std::uint8_t tos, std::size_t& offset) {
    if (tos != tos_) { // Set on the socket when it changes, as picoquic does on Apple; the default of 0 costs no call.
        const int value = tos;
        if (family_ == AF_INET) ::setsockopt(fd_, IPPROTO_IP, IP_TOS, &value, sizeof(value));
        else ::setsockopt(fd_, IPPROTO_IPV6, IPV6_TCLASS, &value, sizeof(value));
        tos_ = tos;
    }
    const bool train = segment != 0 && size > segment;
    while (offset < size) {
        const std::size_t amount = train ? std::min(segment, size - offset) : size - offset;
        iovec vector{const_cast<std::uint8_t*>(data + offset), amount};
        msghdr header{};
        header.msg_name = const_cast<sockaddr_storage*>(&peer);
        header.msg_namelen = static_cast<socklen_t>(address_size(peer));
        header.msg_iov = &vector;
        header.msg_iovlen = 1;
        alignas(cmsghdr) char control[kControlBytes];
        std::size_t used = 0;
        auto add = [&](int level, int type, const void* value, std::size_t length) {
            auto* c = reinterpret_cast<cmsghdr*>(control + used);
            c->cmsg_level = level;
            c->cmsg_type = type;
            c->cmsg_len = CMSG_LEN(length);
            std::memcpy(CMSG_DATA(c), value, length);
            used += CMSG_SPACE(length);
        };
        if (source.ss_family == AF_INET && peer.ss_family == AF_INET) {
            in_pktinfo info{};
            info.ipi_spec_dst = reinterpret_cast<const sockaddr_in*>(&source)->sin_addr;
            if (info.ipi_spec_dst.s_addr != 0) add(IPPROTO_IP, IP_PKTINFO, &info, sizeof(info));
        } else if (source.ss_family == AF_INET6 && peer.ss_family == AF_INET6) {
            in6_pktinfo info{};
            info.ipi6_addr = reinterpret_cast<const sockaddr_in6*>(&source)->sin6_addr;
            if (!IN6_IS_ADDR_UNSPECIFIED(&info.ipi6_addr)) add(IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof(info));
        }
        header.msg_control = used ? control : nullptr;
        header.msg_controllen = static_cast<socklen_t>(used);
        const ssize_t sent = ::sendmsg(fd_, &header, 0);
        ++counters_.send_calls;
        if (sent < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                ++counters_.send_would_block;
                return UdpSend::WouldBlock;
            }
            if (errno == ENOBUFS) { // The interface queue is full: the packet is lost, as on Linux.
                ++counters_.send_dropped;
                offset += amount;
                continue;
            }
            ++counters_.send_errors;
            counters_.last_send_errno = errno;
            return UdpSend::Failed;
        }
        ++counters_.segments_sent;
        counters_.bytes_sent += static_cast<std::uint64_t>(sent);
        offset += amount;
    }
    return UdpSend::Done;
}

} // namespace dv::net::quic
