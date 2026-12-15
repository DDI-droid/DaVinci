#include "netwatch.hpp"

#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <netinet/in.h>
#include <unistd.h>

#include <cerrno>

namespace dv::net::quic {

std::unique_ptr<NetWatch> NetWatch::open() {
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return nullptr;
    sockaddr_nl address{};
    address.nl_family = AF_NETLINK;
    address.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR | RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return nullptr;
    }
    std::unique_ptr<NetWatch> watch(new NetWatch());
    watch->fd_ = fd;
    return watch;
}

NetWatch::~NetWatch() {
    if (fd_ >= 0) ::close(fd_);
}

bool NetWatch::drain() {
    bool changed = false;
    alignas(nlmsghdr) char buffer[8192];
    for (;;) {
        const ssize_t size = ::recv(fd_, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (size <= 0) break;
        int remaining = static_cast<int>(size);
        for (const nlmsghdr* message = reinterpret_cast<const nlmsghdr*>(buffer); NLMSG_OK(message, remaining); message = NLMSG_NEXT(message, remaining)) {
            switch (message->nlmsg_type) {
            case RTM_NEWADDR:
            case RTM_DELADDR:
            case RTM_NEWROUTE:
            case RTM_DELROUTE:
            case RTM_NEWLINK:
            case RTM_DELLINK: changed = true; break;
            default: break;
            }
        }
    }
    return changed;
}

bool NetWatch::source_for(const sockaddr_storage& peer, sockaddr_storage& source) {
    const int fd = ::socket(peer.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    const socklen_t size = peer.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    bool found = false;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&peer), size) == 0) {
        socklen_t length = sizeof(source);
        found = ::getsockname(fd, reinterpret_cast<sockaddr*>(&source), &length) == 0;
    }
    ::close(fd);
    return found;
}

} // namespace dv::net::quic
