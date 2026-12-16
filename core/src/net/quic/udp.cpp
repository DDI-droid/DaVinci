#include "davinci/net/quic/udp.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/errqueue.h>
#include <netinet/in.h>
#include <netinet/udp.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif
#ifndef UDP_GRO
#define UDP_GRO 104
#endif
#ifndef SOL_UDP
#define SOL_UDP 17
#endif

namespace dv::net::quic {

namespace {

constexpr std::size_t kBatch = 16;
constexpr std::size_t kControlBytes = 256;
constexpr std::size_t kPlainBuffer = 2048;
constexpr std::size_t kGroBuffer = 65536;

void set_option(int fd, int level, int name, int value) { ::setsockopt(fd, level, name, &value, sizeof(value)); }

std::string describe(const char* what) { return std::string(what) + ": " + std::strerror(errno); }

} // namespace

std::size_t address_size(const sockaddr_storage& address) { return address.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6); }

bool parse_address(const std::string& text, sockaddr_storage& out) {
    const std::size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon + 1 >= text.size()) return false;
    std::string host = text.substr(0, colon);
    const std::string port_text = text.substr(colon + 1);
    char* end = nullptr;
    const unsigned long port = std::strtoul(port_text.c_str(), &end, 10);
    if (*end != '\0' || port > 65535) return false;
    const bool bracketed = !host.empty() && host.front() == '[';
    if (bracketed) {
        if (host.size() < 3 || host.back() != ']') return false;
        host = host.substr(1, host.size() - 2);
    }
    std::memset(&out, 0, sizeof(out));
    if (!bracketed) {
        auto* v4 = reinterpret_cast<sockaddr_in*>(&out);
        if (::inet_pton(AF_INET, host.c_str(), &v4->sin_addr) == 1) {
            v4->sin_family = AF_INET;
            v4->sin_port = htons(static_cast<std::uint16_t>(port));
            return true;
        }
    }
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&out);
    if (::inet_pton(AF_INET6, host.c_str(), &v6->sin6_addr) != 1) return false;
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(static_cast<std::uint16_t>(port));
    return true;
}

std::string format_address(const sockaddr_storage& address) {
    char text[INET6_ADDRSTRLEN] = {};
    if (address.ss_family == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(&address);
        ::inet_ntop(AF_INET, &v4->sin_addr, text, sizeof(text));
        return std::string(text) + ":" + std::to_string(ntohs(v4->sin_port));
    }
    const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&address);
    ::inet_ntop(AF_INET6, &v6->sin6_addr, text, sizeof(text));
    return "[" + std::string(text) + "]:" + std::to_string(ntohs(v6->sin6_port));
}

bool same_address(const sockaddr_storage& a, const sockaddr_storage& b) {
    if (a.ss_family != b.ss_family) return false;
    if (a.ss_family == AF_INET) {
        const auto* x = reinterpret_cast<const sockaddr_in*>(&a);
        const auto* y = reinterpret_cast<const sockaddr_in*>(&b);
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const auto* x = reinterpret_cast<const sockaddr_in6*>(&a);
    const auto* y = reinterpret_cast<const sockaddr_in6*>(&b);
    return x->sin6_port == y->sin6_port && std::memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(in6_addr)) == 0;
}

bool same_ip(const sockaddr_storage& a, const sockaddr_storage& b) {
    if (a.ss_family != b.ss_family) return false;
    if (a.ss_family == AF_INET) return reinterpret_cast<const sockaddr_in*>(&a)->sin_addr.s_addr == reinterpret_cast<const sockaddr_in*>(&b)->sin_addr.s_addr;
    return std::memcmp(&reinterpret_cast<const sockaddr_in6*>(&a)->sin6_addr, &reinterpret_cast<const sockaddr_in6*>(&b)->sin6_addr, sizeof(in6_addr)) == 0;
}

bool is_wildcard(const sockaddr_storage& address) {
    if (address.ss_family == AF_INET) return reinterpret_cast<const sockaddr_in*>(&address)->sin_addr.s_addr == 0;
    return IN6_IS_ADDR_UNSPECIFIED(&reinterpret_cast<const sockaddr_in6*>(&address)->sin6_addr);
}

void set_port(sockaddr_storage& address, std::uint16_t port) {
    if (address.ss_family == AF_INET) reinterpret_cast<sockaddr_in*>(&address)->sin_port = htons(port);
    else reinterpret_cast<sockaddr_in6*>(&address)->sin6_port = htons(port);
}

std::unique_ptr<UdpSocket> UdpSocket::open(const sockaddr_storage& bind_to, const UdpOptions& options, std::string* error) {
    const int family = bind_to.ss_family;
    const int fd = ::socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (error) *error = describe("socket");
        return nullptr;
    }
    std::unique_ptr<UdpSocket> socket(new UdpSocket());
    socket->fd_ = fd;
    socket->family_ = family;
    if (family == AF_INET6) {
        set_option(fd, IPPROTO_IPV6, IPV6_V6ONLY, 1);
        set_option(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1);
        set_option(fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, IPV6_PMTUDISC_PROBE);
        set_option(fd, IPPROTO_IPV6, IPV6_RECVERR, 1);
        if (options.ecn) set_option(fd, IPPROTO_IPV6, IPV6_RECVTCLASS, 1);
    } else {
        set_option(fd, IPPROTO_IP, IP_PKTINFO, 1);
        set_option(fd, IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_PROBE);
        set_option(fd, IPPROTO_IP, IP_RECVERR, 1);
        if (options.ecn) set_option(fd, IPPROTO_IP, IP_RECVTOS, 1);
    }
    const int receive_bytes = static_cast<int>(std::min<std::size_t>(options.receive_buffer_bytes, 1u << 30));
    const int send_bytes = static_cast<int>(std::min<std::size_t>(options.send_buffer_bytes, 1u << 30));
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &receive_bytes, sizeof(receive_bytes)) != 0) set_option(fd, SOL_SOCKET, SO_RCVBUF, receive_bytes);
    if (::setsockopt(fd, SOL_SOCKET, SO_SNDBUFFORCE, &send_bytes, sizeof(send_bytes)) != 0) set_option(fd, SOL_SOCKET, SO_SNDBUF, send_bytes);
    int effective = 0;
    socklen_t length = sizeof(effective);
    if (::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &effective, &length) == 0) socket->receive_buffer_bytes_ = static_cast<std::size_t>(effective);
    const int enable = 1;
    if (options.gro) socket->gro_ = ::setsockopt(fd, SOL_UDP, UDP_GRO, &enable, sizeof(enable)) == 0;
    int segment = 0;
    length = sizeof(segment);
    socket->gso_ = options.gso && ::getsockopt(fd, SOL_UDP, UDP_SEGMENT, &segment, &length) == 0;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&bind_to), static_cast<socklen_t>(address_size(bind_to))) != 0) {
        if (error) *error = describe("bind");
        return nullptr;
    }
    socklen_t name_length = sizeof(socket->local_);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&socket->local_), &name_length);
    socket->port_ = ntohs(family == AF_INET ? reinterpret_cast<sockaddr_in*>(&socket->local_)->sin_port
                                            : reinterpret_cast<sockaddr_in6*>(&socket->local_)->sin6_port);
    socket->local_text_ = format_address(socket->local_);
    socket->receive_storage_.resize(kBatch * (socket->gro_ ? kGroBuffer : kPlainBuffer));
    return socket;
}

UdpSocket::~UdpSocket() {
    if (fd_ >= 0) ::close(fd_);
}

std::size_t UdpSocket::receive(Handler handler, void* context, std::size_t max_calls) {
    const std::size_t buffer_size = gro_ ? kGroBuffer : kPlainBuffer;
    mmsghdr messages[kBatch];
    iovec vectors[kBatch];
    sockaddr_storage names[kBatch];
    alignas(cmsghdr) char controls[kBatch][kControlBytes];
    std::size_t total = 0;
    for (std::size_t call = 0; call < max_calls; ++call) {
        for (std::size_t i = 0; i < kBatch; ++i) {
            vectors[i].iov_base = receive_storage_.data() + i * buffer_size;
            vectors[i].iov_len = buffer_size;
            std::memset(&messages[i], 0, sizeof(messages[i]));
            messages[i].msg_hdr.msg_name = &names[i];
            messages[i].msg_hdr.msg_namelen = sizeof(names[i]);
            messages[i].msg_hdr.msg_iov = &vectors[i];
            messages[i].msg_hdr.msg_iovlen = 1;
            messages[i].msg_hdr.msg_control = controls[i];
            messages[i].msg_hdr.msg_controllen = kControlBytes;
        }
        const int count = ::recvmmsg(fd_, messages, kBatch, MSG_DONTWAIT, nullptr);
        ++counters_.receive_calls;
        if (count <= 0) break;
        for (int i = 0; i < count; ++i) {
            msghdr& header = messages[i].msg_hdr;
            UdpDatagram datagram;
            datagram.peer = names[i];
            datagram.local = local_;
            std::size_t segment = 0;
            for (cmsghdr* c = CMSG_FIRSTHDR(&header); c != nullptr; c = CMSG_NXTHDR(&header, c)) {
                if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
                    in_pktinfo info;
                    std::memcpy(&info, CMSG_DATA(c), sizeof(info));
                    reinterpret_cast<sockaddr_in*>(&datagram.local)->sin_addr = info.ipi_addr;
                } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
                    in6_pktinfo info;
                    std::memcpy(&info, CMSG_DATA(c), sizeof(info));
                    reinterpret_cast<sockaddr_in6*>(&datagram.local)->sin6_addr = info.ipi6_addr;
                } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS && c->cmsg_len >= CMSG_LEN(1)) {
                    datagram.ecn = static_cast<std::uint8_t>(*reinterpret_cast<const std::uint8_t*>(CMSG_DATA(c)) & 0x03);
                } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS && c->cmsg_len >= CMSG_LEN(sizeof(int))) {
                    int traffic_class = 0;
                    std::memcpy(&traffic_class, CMSG_DATA(c), sizeof(traffic_class));
                    datagram.ecn = static_cast<std::uint8_t>(traffic_class & 0x03);
                } else if (c->cmsg_level == SOL_UDP && c->cmsg_type == UDP_GRO) {
                    const std::size_t bytes = c->cmsg_len - CMSG_LEN(0);
                    if (bytes >= sizeof(int)) {
                        int value = 0;
                        std::memcpy(&value, CMSG_DATA(c), sizeof(value));
                        segment = value > 0 ? static_cast<std::size_t>(value) : 0;
                    } else if (bytes == sizeof(std::uint16_t)) {
                        std::uint16_t value = 0;
                        std::memcpy(&value, CMSG_DATA(c), sizeof(value));
                        segment = value;
                    }
                }
            }
            auto* base = static_cast<std::uint8_t*>(vectors[i].iov_base);
            const std::size_t length = messages[i].msg_len;
            counters_.bytes_received += length;
            if (segment != 0 && length > segment) ++counters_.gro_buffers;
            const std::size_t step = segment != 0 ? segment : std::max<std::size_t>(length, 1);
            for (std::size_t offset = 0; offset < length; offset += step) {
                datagram.data = base + offset;
                datagram.size = std::min(step, length - offset);
                ++counters_.datagrams_received;
                if (datagram.ecn == 0x03) ++counters_.ce_received;
                else if (datagram.ecn != 0) ++counters_.ect_received;
                ++total;
                handler(context, datagram);
            }
        }
        if (static_cast<std::size_t>(count) < kBatch) break;
    }
    return total;
}

std::size_t UdpSocket::receive_errors(ErrorHandler handler, void* context) {
    std::size_t total = 0;
    for (std::size_t round = 0; round < 64; ++round) {
        std::uint8_t quoted[256];
        iovec vector{quoted, sizeof(quoted)};
        sockaddr_storage name{};
        alignas(cmsghdr) char control[kControlBytes];
        msghdr header{};
        header.msg_name = &name;
        header.msg_namelen = sizeof(name);
        header.msg_iov = &vector;
        header.msg_iovlen = 1;
        header.msg_control = control;
        header.msg_controllen = sizeof(control);
        if (::recvmsg(fd_, &header, MSG_ERRQUEUE | MSG_DONTWAIT) < 0) break;
        ++counters_.errors_received;
        for (cmsghdr* c = CMSG_FIRSTHDR(&header); c != nullptr; c = CMSG_NXTHDR(&header, c)) {
            const bool v4 = c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVERR;
            const bool v6 = c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_RECVERR;
            if (!v4 && !v6) continue;
            sock_extended_err extended;
            std::memcpy(&extended, CMSG_DATA(c), sizeof(extended));
            UdpError error;
            error.peer = name;
            error.error = static_cast<int>(extended.ee_errno);
            error.icmp = extended.ee_origin == SO_EE_ORIGIN_ICMP || extended.ee_origin == SO_EE_ORIGIN_ICMP6;
            error.type = extended.ee_type;
            error.code = extended.ee_code;
            ++total;
            handler(context, error);
        }
    }
    return total;
}

UdpSend UdpSocket::send(const std::uint8_t* data, std::size_t size, std::size_t segment, const sockaddr_storage& peer, const sockaddr_storage& source,
                        std::uint8_t tos, std::size_t& offset) {
    const bool train = segment != 0 && size > segment;
    while (offset < size) {
        const std::size_t amount = train && !gso_ ? std::min(segment, size - offset) : size - offset;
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
        if (train && gso_) {
            const std::uint16_t value = static_cast<std::uint16_t>(segment);
            add(SOL_UDP, UDP_SEGMENT, &value, sizeof(value));
        }
        if (source.ss_family == AF_INET && peer.ss_family == AF_INET) {
            in_pktinfo info{};
            info.ipi_spec_dst = reinterpret_cast<const sockaddr_in*>(&source)->sin_addr;
            if (info.ipi_spec_dst.s_addr != 0) add(IPPROTO_IP, IP_PKTINFO, &info, sizeof(info));
        } else if (source.ss_family == AF_INET6 && peer.ss_family == AF_INET6) {
            in6_pktinfo info{};
            info.ipi6_addr = reinterpret_cast<const sockaddr_in6*>(&source)->sin6_addr;
            if (!IN6_IS_ADDR_UNSPECIFIED(&info.ipi6_addr)) add(IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof(info));
        }
        if (tos != 0) {
            const int value = tos;
            if (peer.ss_family == AF_INET) add(IPPROTO_IP, IP_TOS, &value, sizeof(value));
            else add(IPPROTO_IPV6, IPV6_TCLASS, &value, sizeof(value));
        }
        header.msg_control = used ? control : nullptr;
        header.msg_controllen = used;
        const ssize_t sent = ::sendmsg(fd_, &header, 0);
        ++counters_.send_calls;
        if (sent < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                ++counters_.send_would_block;
                return UdpSend::WouldBlock;
            }
            if (errno == ENOBUFS) {
                ++counters_.send_dropped;
                offset += amount;
                continue;
            }
            if (train && gso_ && (errno == EINVAL || errno == EIO || errno == EOPNOTSUPP)) {
                gso_ = false;
                continue;
            }
            ++counters_.send_errors;
            counters_.last_send_errno = errno;
            return UdpSend::Failed;
        }
        if (train && gso_) {
            ++counters_.gso_calls;
            counters_.segments_sent += (amount + segment - 1) / segment;
        } else {
            ++counters_.segments_sent;
        }
        counters_.bytes_sent += static_cast<std::uint64_t>(sent);
        offset += amount;
    }
    return UdpSend::Done;
}

} // namespace dv::net::quic
