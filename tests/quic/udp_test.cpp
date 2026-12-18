#define __APPLE_USE_RFC_3542 // IPV6_TCLASS and IPV6_RECVTCLASS as RFC 3542 defines them, on Apple.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <vector>

#include "davinci/net/quic/udp.hpp"
#include "support.hpp"

using namespace quic_test;
using dv::net::quic::UdpDatagram;
using dv::net::quic::UdpOptions;
using dv::net::quic::UdpSend;
using dv::net::quic::UdpSocket;

namespace {

sockaddr_storage loopback_any(int family = AF_INET) {
    sockaddr_storage address{};
    if (family == AF_INET6) {
        auto* v6 = reinterpret_cast<sockaddr_in6*>(&address);
        v6->sin6_family = AF_INET6;
        v6->sin6_addr = in6addr_loopback;
        return address;
    }
    auto* v4 = reinterpret_cast<sockaddr_in*>(&address);
    v4->sin_family = AF_INET;
    v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

// The type of service byte (IPv4) or traffic class (IPv6) a datagram the socket sends with tos carries on arrival, or -1 when the receiver saw none.
int tos_on_arrival(UdpSocket& sender, int receiver, const sockaddr_storage& to, std::uint8_t tos) {
    const std::uint8_t payload[100] = {};
    std::size_t offset = 0;
    REQUIRE(sender.send(payload, sizeof(payload), 0, to, sockaddr_storage{}, tos, offset) == UdpSend::Done);
    char data[256];
    alignas(cmsghdr) char control[128];
    iovec vector{data, sizeof(data)};
    msghdr header{};
    header.msg_iov = &vector;
    header.msg_iovlen = 1;
    header.msg_control = control;
    header.msg_controllen = sizeof(control);
    REQUIRE(::recvmsg(receiver, &header, 0) == 100);
    for (cmsghdr* c = CMSG_FIRSTHDR(&header); c != nullptr; c = CMSG_NXTHDR(&header, c)) {
        if (c->cmsg_level == IPPROTO_IP && (c->cmsg_type == IP_TOS || c->cmsg_type == IP_RECVTOS)) // Linux names the byte IP_TOS, Apple IP_RECVTOS.
            return *reinterpret_cast<unsigned char*>(CMSG_DATA(c));
        if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_TCLASS) {
            int value = -1;
            std::memcpy(&value, CMSG_DATA(c), sizeof(value));
            return value;
        }
    }
    return -1;
}

struct Collected {
    std::vector<std::vector<std::uint8_t>> datagrams;
};

void collect(void* context, const UdpDatagram& datagram) {
    static_cast<Collected*>(context)->datagrams.emplace_back(datagram.data, datagram.data + datagram.size);
}

} // namespace

TEST_CASE("udp: a train of segments arrives as separate datagrams, with offload and without") {
    for (const bool offload : {true, false}) {
        UdpOptions options;
        options.gso = offload;
        options.gro = offload;
        std::string error;
        auto receiver = UdpSocket::open(loopback_any(), options, &error);
        auto sender = UdpSocket::open(loopback_any(), options, &error);
        REQUIRE(receiver);
        REQUIRE(sender);
        std::vector<std::uint8_t> train(1200 * 5 + 300);
        for (std::size_t i = 0; i < train.size(); ++i) train[i] = static_cast<std::uint8_t>(i * 7 + 1);
        std::size_t offset = 0;
        CHECK(sender->send(train.data(), train.size(), 1200, receiver->local(), sockaddr_storage{}, 0, offset) == UdpSend::Done);
        CHECK(offset == train.size());
        Collected collected;
        REQUIRE(wait_until(
            [&] {
                receiver->receive(&collect, &collected, 4);
                return collected.datagrams.size() >= 6;
            },
            2000));
        REQUIRE(collected.datagrams.size() == 6);
        std::size_t position = 0;
        for (const auto& datagram : collected.datagrams) {
            REQUIRE(position + datagram.size() <= train.size());
            CHECK(std::memcmp(datagram.data(), train.data() + position, datagram.size()) == 0);
            position += datagram.size();
        }
        CHECK(position == train.size());
        CHECK(collected.datagrams.back().size() == 300);
    }
}

TEST_CASE("udp: the type of service set on a send reaches the receiver, back to 0 when it is unset, and the ECN bits stay 00") {
    for (const int family : {AF_INET, AF_INET6}) {
        const int receiver = ::socket(family, SOCK_DGRAM, 0);
        REQUIRE(receiver >= 0);
        sockaddr_storage address = loopback_any(family);
        const socklen_t size = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        if (::bind(receiver, reinterpret_cast<sockaddr*>(&address), size) != 0) {
            MESSAGE("this machine has no IPv6 loopback");
            ::close(receiver);
            continue;
        }
        socklen_t length = size;
        ::getsockname(receiver, reinterpret_cast<sockaddr*>(&address), &length);
        const int on = 1;
        if (family == AF_INET) ::setsockopt(receiver, IPPROTO_IP, IP_RECVTOS, &on, sizeof(on));
        else ::setsockopt(receiver, IPPROTO_IPV6, IPV6_RECVTCLASS, &on, sizeof(on));
        timeval timeout{1, 0};
        ::setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        auto sender = UdpSocket::open(loopback_any(family), UdpOptions{}, nullptr);
        REQUIRE(sender);
        constexpr std::uint8_t kExpedited = 46 << 2;
        for (const std::uint8_t tos : {std::uint8_t{0}, kExpedited, std::uint8_t{0}}) {
            const int seen = tos_on_arrival(*sender, receiver, address, tos);
            INFO("family " << family << ", sent with " << int(tos));
            CHECK(seen == tos);
            CHECK((seen & 3) == 0); // ECN off: the datagram is neither ECN-capable nor marked.
        }
        ::close(receiver);
    }
}

TEST_CASE("udp: addresses are read and written in the forms an endpoint uses") {
    sockaddr_storage v4{};
    REQUIRE(dv::net::quic::parse_address("10.1.2.3:4433", v4));
    CHECK(dv::net::quic::format_address(v4) == "10.1.2.3:4433");
    sockaddr_storage v6{};
    REQUIRE(dv::net::quic::parse_address("[2001:db8::7]:99", v6));
    CHECK(dv::net::quic::format_address(v6) == "[2001:db8::7]:99");
    sockaddr_storage none{};
    CHECK_FALSE(dv::net::quic::parse_address("example.com:80", none));
    CHECK_FALSE(dv::net::quic::parse_address("10.1.2.3", none));
    CHECK_FALSE(dv::net::quic::parse_address("10.1.2.3:70000", none));
    CHECK(dv::net::quic::same_address(v4, v4));
    CHECK_FALSE(dv::net::quic::same_address(v4, v6));
}
