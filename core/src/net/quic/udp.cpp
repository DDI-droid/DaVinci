#include "davinci/net/quic/udp.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <span>

namespace dv::net::quic {

namespace {

std::span<const std::uint8_t> bytes_of(const sockaddr_storage& address) {
    if (address.ss_family == AF_INET) return {reinterpret_cast<const std::uint8_t*>(&reinterpret_cast<const sockaddr_in*>(&address)->sin_addr), sizeof(in_addr)};
    return {reinterpret_cast<const std::uint8_t*>(&reinterpret_cast<const sockaddr_in6*>(&address)->sin6_addr), sizeof(in6_addr)};
}

// Whether the card's network has the address, as another machine's.
bool leads_to(const Card& card, const sockaddr_storage& address) {
    if (card.address.ss_family != address.ss_family || same_ip(card.address, address)) return false;
    const auto to = bytes_of(address), own = bytes_of(card.address), mask = bytes_of(card.mask);
    for (std::size_t i = 0; i < to.size(); ++i)
        if ((to[i] ^ own[i]) & mask[i]) return false;
    return true;
}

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

bool source_for(const sockaddr_storage& peer, sockaddr_storage& source) {
#ifdef SOCK_CLOEXEC
    const int fd = ::socket(peer.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
#else
    const int fd = ::socket(peer.ss_family, SOCK_DGRAM, 0);
#endif
    if (fd < 0) return false;
    bool found = false;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&peer), static_cast<socklen_t>(address_size(peer))) == 0) {
        socklen_t length = sizeof(source);
        found = ::getsockname(fd, reinterpret_cast<sockaddr*>(&source), &length) == 0;
    }
    ::close(fd);
    return found;
}

std::vector<sockaddr_storage> interface_addresses() {
    std::vector<sockaddr_storage> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return out;
    for (const ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
        if (entry->ifa_addr == nullptr || (entry->ifa_flags & IFF_UP) == 0 || (entry->ifa_flags & IFF_LOOPBACK) != 0) continue;
        const int family = entry->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) continue;
        if (family == AF_INET6 && IN6_IS_ADDR_LINKLOCAL(&reinterpret_cast<const sockaddr_in6*>(entry->ifa_addr)->sin6_addr)) continue;
        sockaddr_storage address{};
        std::memcpy(&address, entry->ifa_addr, family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
        set_port(address, 0);
        bool seen = false;
        for (const sockaddr_storage& other : out) seen = seen || same_address(other, address);
        if (!seen) out.push_back(address);
    }
    ::freeifaddrs(list);
    return out;
}

std::vector<Card> cards() {
    std::vector<Card> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return out;
    for (const ifaddrs* entry = list; entry != nullptr; entry = entry->ifa_next) {
        if (entry->ifa_addr == nullptr || entry->ifa_netmask == nullptr || (entry->ifa_flags & IFF_RUNNING) == 0 || (entry->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) != 0) continue;
        const int family = entry->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) continue;
        const std::size_t size = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        Card card;
        std::memcpy(&card.address, entry->ifa_addr, size);
        std::memcpy(&card.mask, entry->ifa_netmask, size);
        std::ifstream("/sys/class/net/" + std::string(entry->ifa_name) + "/speed") >> card.speed;
        out.push_back(card);
    }
    ::freeifaddrs(list);
    return out;
}

long speed_to(const sockaddr_storage& address, const std::vector<Card>& cards) {
    long most = 0;
    for (const Card& card : cards)
        if (leads_to(card, address)) most = std::max({most, card.speed, 1L});
    return most;
}

UdpSocket::~UdpSocket() {
    if (fd_ >= 0) ::close(fd_);
}

} // namespace dv::net::quic
