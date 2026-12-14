#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <thread>

#include "support.hpp"

using namespace quic_test;

namespace {

// A router that answers PCP, or only NAT-PMP, on a loopback port.
class Gateway {
public:
    explicit Gateway(bool speaks_pcp) : speaks_pcp_(speaks_pcp) {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        socklen_t length = sizeof(address);
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { run(); });
    }

    ~Gateway() {
        stopping_ = true;
        thread_.join();
        ::close(fd_);
    }

    std::uint16_t port() const { return port_; }
    std::uint16_t shift() const { return speaks_pcp_ ? 1000 : 2000; }

private:
    void run() {
        while (!stopping_) {
            pollfd poller{fd_, POLLIN, 0};
            if (::poll(&poller, 1, 50) <= 0) continue;
            std::uint8_t request[128];
            sockaddr_in from{};
            socklen_t length = sizeof(from);
            const ssize_t size = ::recvfrom(fd_, request, sizeof(request), 0, reinterpret_cast<sockaddr*>(&from), &length);
            std::uint8_t reply[64] = {};
            std::size_t reply_size = 0;
            if (size == 60 && request[0] == 2 && request[1] == 1) {
                if (speaks_pcp_) {
                    std::memcpy(reply, request, 60);
                    reply[1] = 0x81;
                    reply[3] = 0;
                    std::memset(reply + 8, 0, 16);
                    const std::uint16_t assigned = static_cast<std::uint16_t>(((request[40] << 8) | request[41]) + shift());
                    reply[42] = static_cast<std::uint8_t>(assigned >> 8);
                    reply[43] = static_cast<std::uint8_t>(assigned & 0xFF);
                    std::memset(reply + 44, 0, 16);
                    reply[54] = 0xFF;
                    reply[55] = 0xFF;
                    reply[56] = 203;
                    reply[58] = 113;
                    reply[59] = 7;
                    reply_size = 60;
                } else {
                    reply[1] = 0x80;
                    reply[3] = 1;
                    reply_size = 8;
                }
            } else if (size == 2 && request[0] == 0 && request[1] == 0) {
                reply[1] = 128;
                reply[8] = 203;
                reply[10] = 113;
                reply[11] = 7;
                reply_size = 12;
            } else if (size == 12 && request[0] == 0 && request[1] == 1) {
                const std::uint16_t assigned = static_cast<std::uint16_t>(((request[4] << 8) | request[5]) + shift());
                reply[1] = 129;
                reply[10] = static_cast<std::uint8_t>(assigned >> 8);
                reply[11] = static_cast<std::uint8_t>(assigned & 0xFF);
                std::memcpy(reply + 12, request + 8, 4);
                reply_size = 16;
            }
            if (reply_size) ::sendto(fd_, reply, reply_size, 0, reinterpret_cast<sockaddr*>(&from), length);
        }
    }

    bool speaks_pcp_;
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

bool has_ipv6_loopback() {
    const int fd = ::socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) return false;
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_loopback;
    const bool ok = ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    return ok;
}

} // namespace

TEST_CASE("quic reach: the same stack connects over IPv6") {
    if (!has_ipv6_loopback()) {
        MESSAGE("this machine has no IPv6 loopback");
        return;
    }
    Pair pair(nullptr, nullptr, "[::1]:0");
    pair.connect();
    const std::vector<Record> one{event_record()};
    REQUIRE(pair.client->send(Pair::kLink, std::span<const Record>(one)).accepted_records == 1);
    CHECK(pair.wait([&] { return pair.server_side->sink.event_delay_us.size() == 1; }, 10000));
}

TEST_CASE("quic reach: a port mapping the router grants is reported, with PCP and with NAT-PMP") {
    for (const bool speaks_pcp : {true, false}) {
        Gateway gateway(speaks_pcp);
        Pair pair([&](QuicConfig& config) {
            config.port_mapping.enabled = true;
            config.port_mapping.gateway = "127.0.0.1";
            config.port_mapping.gateway_port = gateway.port();
            config.port_mapping.lifetime_seconds = 60;
        });
        const std::string address = address_of(*pair.server);
        const int port = std::stoi(address.substr(address.rfind(':') + 1));
        REQUIRE(wait_until([&] { return pair.server->external_address().has_value(); }, 8000));
        CHECK(*pair.server->external_address() == "203.0.113.7:" + std::to_string(port + gateway.shift()));
    }
}

TEST_CASE("quic reach: a network that answers nothing fails clearly and keeps trying quietly") {
    QuicConfig config = make_config(make_identity("client"));
    config.handshake_timeout_ms = 1000;
    QuicStack stack(std::move(config));
    REQUIRE(stack.error().empty());
    Side side(stack, 1);
    const std::vector<std::byte> endpoint = bytes_of("127.0.0.1:41999");
    REQUIRE(stack.apply(LinkIntent{LinkIntentKind::Open, 1, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            side.pump();
            return side.errors >= 1;
        },
        15000));
    CHECK(side.last_error == LinkError::Unreachable);
    CHECK(side.ups == 0);
    wait_until(
        [&] {
            side.pump();
            return false;
        },
        3000);
    CHECK(side.errors == 1);
    CHECK(side.ups == 0);
    Record record = data_record(1, 1, 100);
    CHECK(stack.send(1, std::span<const Record>(&record, 1)).code == SendCode::LinkDown);
}

TEST_CASE("quic reach: a pinned key is checked") {
    Pair pair;
    pair.connect();
    const std::string fingerprint = key_fingerprint(pair.client_side->peer_key);
    REQUIRE(fingerprint.size() == 64);
    const std::string address = address_of(*pair.server);

    QuicStack pinned(make_config(make_identity("pinned")));
    Side pinned_side(pinned, 5);
    const std::vector<std::byte> good = bytes_of(address + "#" + fingerprint);
    REQUIRE(pinned.apply(LinkIntent{LinkIntentKind::Open, 5, std::span<const std::byte>(good)}) == IntentResult::Accepted);
    CHECK(wait_until(
        [&] {
            pinned_side.pump();
            return pinned_side.ups >= 1;
        },
        15000));
    CHECK(pinned_side.errors == 0);

    QuicStack wrong(make_config(make_identity("wrong")));
    Side wrong_side(wrong, 6);
    const std::vector<std::byte> bad = bytes_of(address + "#" + std::string(64, '0'));
    REQUIRE(wrong.apply(LinkIntent{LinkIntentKind::Open, 6, std::span<const std::byte>(bad)}) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            wrong_side.pump();
            return wrong_side.errors >= 1;
        },
        15000));
    CHECK(wrong_side.last_error == LinkError::KeyProofFailed);
    CHECK(wrong_side.ups == 0);
}

TEST_CASE("quic reach: a listener's key hook decides who may connect") {
    Pair pair([](QuicConfig& config) { config.accept_peer = [](std::span<const std::byte>) { return false; }; });
    const std::vector<std::byte> endpoint = bytes_of(address_of(*pair.server));
    REQUIRE(pair.client->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(pair.wait([&] { return pair.client_side->errors >= 1; }, 15000));
    CHECK(pair.client_side->last_error == LinkError::KeyProofFailed);
    CHECK(pair.client_side->ups == 0);
    CHECK(pair.server_side->ups == 0);
}

TEST_CASE("quic reach: a connection migrates to a new local address and keeps its session") {
    Pair pair;
    pair.connect();
    const auto before = pair.client->link_stats(Pair::kLink);
    REQUIRE(before.has_value());
    Record first = data_record(1, 1, 2 * kMiB);
    const SendResult sent_first = pair.client->send(Pair::kLink, std::span<const Record>(&first, 1));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent_first.first_id) != 0; }, 30000));
    REQUIRE(pair.client->migrate(Pair::kLink, "127.0.0.2"));
    REQUIRE(pair.wait([&] { return pair.client->link_stats(Pair::kLink)->migrations == 1; }, 5000));
    Record second = data_record(1, 1, 4 * kMiB);
    const SendResult sent_second = pair.client->send(Pair::kLink, std::span<const Record>(&second, 1));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent_second.first_id) != 0; }, 30000));
    const auto after = pair.client->link_stats(Pair::kLink);
    REQUIRE(after.has_value());
    CHECK(after->connections == 1);
    CHECK(after->resumes_applied == 0);
    CHECK(after->own_epoch == before->own_epoch);
    CHECK(pair.client_side->downs == 0);
    CHECK(pair.server_side->downs == 0);
    CHECK(pair.server_side->sink.corrupt == 0);
}

TEST_CASE("quic reach: a dialer that restarts is a new session and the listener says so") {
    Pair pair;
    pair.connect();
    Record record = data_record(1, 1, 3 * kMiB);
    const SendResult sent = pair.client->send(Pair::kLink, std::span<const Record>(&record, 1));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent.first_id) != 0; }, 30000));
    const std::uint64_t first_epoch = pair.server->link_stats(pair.server_side->link)->peer_epoch;
    REQUIRE(pair.client->apply(LinkIntent{LinkIntentKind::Abandon, Pair::kLink, {}}) == IntentResult::Accepted);
    const std::vector<std::byte> endpoint = bytes_of(address_of(*pair.server));
    REQUIRE(pair.wait([&] { return pair.server_side->downs >= 1; }, 10000));
    REQUIRE(pair.client->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(pair.wait([&] { return pair.server_side->ups >= 2; }, 15000));
    CHECK(pair.server->link_stats(pair.server_side->link)->peer_epoch != first_epoch);
}
