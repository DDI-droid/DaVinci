#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "support.hpp"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 // Apple has no such flag; the socket is set not to raise SIGPIPE instead.
#endif

using namespace quic_test;

namespace {

// A router that answers PCP, or only NAT-PMP, on a loopback port.
class Gateway {
public:
    using Address = std::array<std::uint8_t, 4>;
    explicit Gateway(bool speaks_pcp, const Address& outside = {203, 0, 113, 7}) : speaks_pcp_(speaks_pcp), outside_(outside) {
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
    // Requests that asked for a mapping, and that asked for one to end.
    int asked() const { return asked_.load(); }
    int released() const { return released_.load(); }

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
                if (speaks_pcp_ && request[4] == 0 && request[5] == 0 && request[6] == 0 && request[7] == 0) ++released_;
                else ++asked_;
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
                    std::copy(outside_.begin(), outside_.end(), reply + 56);
                    reply_size = 60;
                } else {
                    reply[1] = 0x80;
                    reply[3] = 1;
                    reply_size = 8;
                }
            } else if (size == 2 && request[0] == 0 && request[1] == 0) {
                reply[1] = 128;
                std::copy(outside_.begin(), outside_.end(), reply + 8);
                reply_size = 12;
            } else if (size == 12 && request[0] == 0 && request[1] == 1) {
                const std::uint16_t assigned = static_cast<std::uint16_t>(((request[4] << 8) | request[5]) + shift());
                if (request[8] == 0 && request[9] == 0 && request[10] == 0 && request[11] == 0) ++released_;
                reply[1] = 129;
                std::memcpy(reply + 8, request + 4, 2);
                reply[10] = static_cast<std::uint8_t>(assigned >> 8);
                reply[11] = static_cast<std::uint8_t>(assigned & 0xFF);
                std::memcpy(reply + 12, request + 8, 4);
                reply_size = 16;
            }
            if (reply_size) ::sendto(fd_, reply, reply_size, 0, reinterpret_cast<sockaddr*>(&from), length);
        }
    }

    bool speaks_pcp_;
    Address outside_;
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<int> asked_{0};
    std::atomic<int> released_{0};
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

// A router that speaks UPnP IGD over HTTP on loopback: its description, and the SOAP calls for the external address and port mappings.
class FakeIgd {
public:
    FakeIgd() {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        const int enable = 1;
        ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        ::listen(listener_, 8);
        socklen_t length = sizeof(address);
        ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { run(); });
    }

    ~FakeIgd() {
        stopping_ = true;
        thread_.join();
        ::close(listener_);
    }

    std::string root_url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/rootDesc.xml"; }
    std::string external_ip() const { return "203.0.113.9"; }
    std::string added_port() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return added_port_;
    }
    std::string added_protocol() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return added_protocol_;
    }
    int adds() const { return adds_.load(); }
    int deletes() const { return deletes_.load(); }
    // Refuses a mapping for a time with this error, and counts those asked for without an end.
    void refuse_leases(int error) { refusal_ = error; }
    int without_end() const { return without_end_.load(); }

private:
    static std::string between(const std::string& text, const std::string& open, const std::string& close) {
        const std::size_t begin = text.find(open);
        if (begin == std::string::npos) return {};
        const std::size_t end = text.find(close, begin + open.size());
        return end == std::string::npos ? std::string() : text.substr(begin + open.size(), end - begin - open.size());
    }

    static std::string description() {
        return "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
               "<device><deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType><friendlyName>fake</friendlyName><deviceList>"
               "<device><deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType><deviceList>"
               "<device><deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType><serviceList><service>"
               "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType><serviceId>urn:upnp-org:serviceId:WANIPConn1</serviceId>"
               "<controlURL>/ctl/IPConn</controlURL><eventSubURL>/evt/IPConn</eventSubURL><SCPDURL>/WANIPCn.xml</SCPDURL>"
               "</service></serviceList></device></deviceList></device></deviceList></device></root>";
    }

    static std::string soap(const std::string& action, const std::string& fields) {
        return "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
               "<s:Body><u:" + action + "Response xmlns:u=\"urn:schemas-upnp-org:service:WANIPConnection:1\">" + fields + "</u:" + action +
               "Response></s:Body></s:Envelope>";
    }

    void serve(int client) {
#ifdef SO_NOSIGPIPE
        const int quiet = 1;
        ::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &quiet, sizeof(quiet));
#endif
        std::string request;
        char buffer[2048];
        std::size_t body_at = std::string::npos;
        std::size_t body_length = 0;
        while (body_at == std::string::npos || request.size() < body_at + body_length) {
            pollfd poller{client, POLLIN, 0};
            if (::poll(&poller, 1, 2000) <= 0) break;
            const ssize_t got = ::recv(client, buffer, sizeof(buffer), 0);
            if (got <= 0) break;
            request.append(buffer, static_cast<std::size_t>(got));
            const std::size_t end = request.find("\r\n\r\n");
            if (end != std::string::npos && body_at == std::string::npos) {
                body_at = end + 4;
                const std::string length = between(request, "Content-Length: ", "\r\n");
                const std::string lower = between(request, "CONTENT-LENGTH: ", "\r\n");
                body_length = length.empty() ? (lower.empty() ? 0 : std::stoul(lower)) : std::stoul(length);
            }
        }
        std::string body;
        if (request.rfind("GET ", 0) == 0) {
            body = description();
        } else {
            const std::string action = between(request, "#", "\"");
            const std::string payload = body_at == std::string::npos ? std::string() : request.substr(body_at);
            if (action == "GetExternalIPAddress") {
                body = soap(action, "<NewExternalIPAddress>" + external_ip() + "</NewExternalIPAddress>");
            } else if (action == "AddPortMapping") {
                const bool endless = between(payload, "<NewLeaseDuration>", "</NewLeaseDuration>") == "0";
                if (endless) ++without_end_;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    added_port_ = between(payload, "<NewExternalPort>", "</NewExternalPort>");
                    added_protocol_ = between(payload, "<NewProtocol>", "</NewProtocol>");
                }
                ++adds_;
                body = soap(action, refusal_ && !endless ? "<errorCode>" + std::to_string(refusal_) + "</errorCode>" : "");
            } else if (action == "DeletePortMapping") {
                ++deletes_;
                body = soap(action, "");
            }
        }
        const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        ::send(client, response.data(), response.size(), MSG_NOSIGNAL);
        ::close(client);
    }

    void run() {
        while (!stopping_) {
            pollfd poller{listener_, POLLIN, 0};
            if (::poll(&poller, 1, 50) <= 0) continue;
            const int client = ::accept(listener_, nullptr, nullptr);
            if (client >= 0) serve(client);
        }
    }

    int listener_ = -1;
    std::uint16_t port_ = 0;
    mutable std::mutex mutex_;
    std::string added_port_;
    std::string added_protocol_;
    std::atomic<int> adds_{0};
    std::atomic<int> deletes_{0};
    std::atomic<int> refusal_{0};
    std::atomic<int> without_end_{0};
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

// A UDP port nothing answers on: it takes what is sent and says nothing, so no ICMP error comes back.
class Blackhole {
public:
    explicit Blackhole(const std::string& host = "127.0.0.1") : host_(host) {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        ::inet_pton(AF_INET, host_.c_str(), &address.sin_addr);
        ::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        socklen_t length = sizeof(address);
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &length);
        port_ = ntohs(address.sin_port);
    }
    ~Blackhole() { ::close(fd_); }
    std::string address() const { return host_ + ":" + std::to_string(port_); }

private:
    std::string host_;
    int fd_ = -1;
    std::uint16_t port_ = 0;
};

// A UDP port on the server's host with nothing bound to it, for as long as no one else takes it.
std::string closed_port_address() {
    const ServerNamespace inside;
    Blackhole hole(profile().server_host);
    return hole.address();
}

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

TEST_CASE("quic reach: a port mapping the router grants is reported, with PCP and with NAT-PMP, and ended with the stack") {
    for (const bool speaks_pcp : {true, false}) {
        Gateway gateway(speaks_pcp);
        {
            Pair pair([&](QuicConfig& config) {
                config.port_mapping.enabled = true;
                config.port_mapping.gateway = "127.0.0.1";
                config.port_mapping.gateway_port = gateway.port();
                config.port_mapping.lifetime_seconds = 60;
                config.port_mapping.upnp = false;
            });
            const std::string address = address_of(*pair.server);
            const int port = std::stoi(address.substr(address.rfind(':') + 1));
            REQUIRE(wait_until([&] { return pair.server->external_address().has_value(); }, 8000));
            CHECK(*pair.server->external_address() == "203.0.113.7:" + std::to_string(static_cast<std::uint16_t>(port + gateway.shift()))); // A port, as the gateway wraps it: Apple picks ports up to 65535.
            const std::vector<std::string> own = pair.server->addresses();
            CHECK(own == std::vector<std::string>{address, *pair.server->external_address()});
        }
        CHECK(wait_until([&] { return gateway.released() >= 1; }, 3000));
    }
}

TEST_CASE("quic reach: a router behind another gives an address that isn't public, which this stack doesn't name as one of its own") {
    using Address = Gateway::Address;
    for (const Address& outside : {Address{192, 168, 1, 7}, Address{10, 1, 2, 3}, Address{172, 16, 0, 9}, Address{100, 64, 0, 9}}) {
        Gateway gateway(true, outside);
        Pair pair([&](QuicConfig& config) {
            config.port_mapping.enabled = true;
            config.port_mapping.gateway = "127.0.0.1";
            config.port_mapping.gateway_port = gateway.port();
            config.port_mapping.upnp = false;
        });
        REQUIRE(wait_until([&] { return gateway.asked() > 0; }, 8000));
        CHECK_FALSE(wait_until([&] { return pair.server->external_address().has_value(); }, 500));
        CHECK(pair.server->addresses() == std::vector<std::string>{address_of(*pair.server)});
    }
}

TEST_CASE("quic reach: a router that speaks only UPnP IGD gets the port mapping too, and loses it when the stack ends") {
    FakeIgd igd;
    std::string listening_port;
    {
        Pair pair([&](QuicConfig& config) {
            config.port_mapping.enabled = true;
            config.port_mapping.gateway = "127.0.0.1";
            config.port_mapping.gateway_port = 9;
            config.port_mapping.upnp_root_url = igd.root_url();
            config.port_mapping.lifetime_seconds = 60;
        });
        const std::string address = address_of(*pair.server);
        listening_port = address.substr(address.rfind(':') + 1);
        REQUIRE(wait_until([&] { return pair.server->external_address().has_value(); }, 15000));
        CHECK(*pair.server->external_address() == igd.external_ip() + ":" + listening_port);
        CHECK(igd.added_port() == listening_port);
        CHECK(igd.added_protocol() == "UDP");
        CHECK(igd.adds() >= 1);
    }
    CHECK(igd.deletes() == 1);
}

TEST_CASE("quic reach: a router is asked over UPnP for a port without an end only when it says that it gives none for a time") {
    for (const int refusal : {725, 718}) {
        FakeIgd igd;
        igd.refuse_leases(refusal);
        Pair pair([&](QuicConfig& config) {
            config.port_mapping.enabled = true;
            config.port_mapping.gateway = "127.0.0.1";
            config.port_mapping.gateway_port = 9;
            config.port_mapping.upnp_root_url = igd.root_url();
        });
        const bool given = wait_until([&] { return pair.server->external_address().has_value(); }, 3000);
        INFO("refused with " << refusal);
        CHECK(igd.adds() > 0);
        CHECK(given == (refusal == 725));
        CHECK(igd.without_end() == (refusal == 725 ? 1 : 0));
    }
}

TEST_CASE("quic reach: a network that answers nothing fails clearly and keeps trying quietly") {
    Blackhole hole;
    QuicConfig config = make_config(make_identity("client"));
    config.handshake_timeout_ms = 1000;
    QuicStack stack(std::move(config));
    REQUIRE(stack.error().empty());
    Side side(stack, 1);
    const std::vector<std::byte> endpoint = bytes_of(hole.address());
    REQUIRE(stack.apply(LinkIntent{LinkIntentKind::Open, 1, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            side.pump();
            return side.errors >= 1;
        },
        15000));
    CHECK(side.last_error == LinkError::Unreachable);
    CHECK(stack.link_stats(1)->last_failure.find("no answer") != std::string::npos);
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

TEST_CASE("quic reach: a peer with nothing on its port is reported refused at once, long before the handshake time") {
#if defined(__APPLE__)
    MESSAGE("Apple passes no ICMP error to a socket that is not connected: a refused port fails as no answer after the handshake time, as the test above shows");
    return;
#endif
    QuicConfig config = make_config(make_identity("client"));
    config.handshake_timeout_ms = 20000;
    QuicStack stack(std::move(config));
    REQUIRE(stack.error().empty());
    Side side(stack, 1);
    const std::vector<std::byte> endpoint = bytes_of(closed_port_address());
    const auto started = std::chrono::steady_clock::now();
    REQUIRE(stack.apply(LinkIntent{LinkIntentKind::Open, 1, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            side.pump();
            return side.errors >= 1;
        },
        4000));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    std::printf("REACH refused [%s] reported_after_ms=%lld\n", profile().tag.c_str(), static_cast<long long>(elapsed_ms));
    CHECK(side.last_error == LinkError::Unreachable);
    const auto stats = stack.link_stats(1);
    REQUIRE(stats.has_value());
    CHECK(stats->network_errors >= 1);
    CHECK(stats->last_failure.find("refused") != std::string::npos);
}

TEST_CASE("quic reach: a first dial whose listener's first datagram is lost comes up within two handshake retransmits, with no error") {
    Pair pair;
    UdpRelay relay(address_of(*pair.server));
    relay.drop_next(UdpRelay::From::Server);
    pair.dial_address = relay.address();
    const auto started = std::chrono::steady_clock::now();
    pair.connect();
    const double connect_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    const auto link = pair.client->link_stats(Pair::kLink);
    REQUIRE(link.has_value());
    std::printf("REACH first_answer_lost [%s] connect_ms=%.0f dropped=%d client_errors=%d last_error=%d last_failure='%s' last_close='%s'\n", profile().tag.c_str(),
                connect_ms, relay.dropped(), pair.client_side->errors, int(pair.client_side->last_error), link->last_failure.c_str(), link->last_close.c_str());
    CHECK(relay.dropped() == 1);
    CHECK(pair.client_side->errors == 0);
    CHECK(pair.server_side->errors == 0);
}

TEST_CASE("quic reach: a host name is resolved off the loop and again before every dial") {
    std::atomic<int> lookups{0};
    Pair pair({}, [&lookups](QuicConfig& config) {
        config.resolve = [&lookups](const std::string& host) {
            ++lookups;
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            return host == "node.example.test" ? std::vector<std::string>{"127.0.0.1"} : std::vector<std::string>{};
        };
    });
    QuicStack other(make_config(make_identity("other"), {"127.0.0.1:0"}));
    Side other_side(other);
    UdpRelay relay(address_of(*pair.server)); // Every dial to the name passes it.
    const std::string address = relay.address();
    const std::vector<std::byte> named = bytes_of("node.example.test:" + address.substr(address.rfind(':') + 1));
    const std::vector<std::byte> numeric = bytes_of(address_of(other));
    REQUIRE(pair.client->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(named)}) == IntentResult::Accepted);
    REQUIRE(pair.client->apply(LinkIntent{LinkIntentKind::Open, 2, std::span<const std::byte>(numeric)}) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            pair.pump();
            other_side.pump();
            return other_side.ups >= 1;
        },
        600));
    CHECK(pair.server_side->ups == 0);
    REQUIRE(pair.wait([&] { return pair.server_side->ups >= 1; }, 10000));
    const int first = relay.dials();
    CHECK(lookups.load() == first);
    REQUIRE(QuicStackTesting::break_connection(*pair.client, Pair::kLink));
    REQUIRE(pair.wait([&] { return pair.server_side->ups >= 2; }, 15000));
    const auto link = pair.client->link_stats(Pair::kLink);
    REQUIRE(link.has_value());
    std::printf("REACH host_name [%s] lookups=%d dials=%d before_break=%d last_failure='%s' last_close='%s'\n", profile().tag.c_str(), lookups.load(), relay.dials(), first,
                link->last_failure.c_str(), link->last_close.c_str());
    CHECK(lookups.load() == relay.dials());
    CHECK(relay.dials() > first);
    CHECK(relay.dials() <= 3); // One for each connection, and one more: a late answer from the key thread can come on either.
}

TEST_CASE("quic reach: a host name that does not resolve fails clearly and keeps trying quietly") {
    QuicConfig config = make_config(make_identity("client"));
    config.resolve = [](const std::string&) { return std::vector<std::string>{}; };
    QuicStack stack(std::move(config));
    REQUIRE(stack.error().empty());
    Side side(stack, 1);
    const std::vector<std::byte> endpoint = bytes_of("nowhere.example.test:4433");
    REQUIRE(stack.apply(LinkIntent{LinkIntentKind::Open, 1, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            side.pump();
            return side.errors >= 1;
        },
        5000));
    CHECK(side.last_error == LinkError::Unreachable);
    CHECK(stack.link_stats(1)->last_failure.find("resolve") != std::string::npos);
    wait_until(
        [&] {
            side.pump();
            return false;
        },
        1500);
    CHECK(side.errors == 1);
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

TEST_CASE("quic reach: a key hook that is slow is counted and reported") {
    Pair pair([](QuicConfig& config) {
        config.accept_peer = [](std::span<const std::byte>) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return true;
        };
    });
    pair.connect();
    CHECK(wait_until([&] { return pair.server->warning().find("key hook") != std::string::npos; }, 3000));
}

TEST_CASE("quic reach: a key hook that is slow holds up neither the loop nor the other links, and its answer lets the dialer in on a later attempt") {
    std::atomic<int> calls{0};
    std::atomic<std::uint64_t> slept_from{0};
    std::atomic<std::uint64_t> slept_until{0};
    Pair pair([&](QuicConfig& config) {
        config.accept_peer = [&](std::span<const std::byte>) {
            if (calls.fetch_add(1) > 0) {
                slept_from = now_ns();
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                slept_until = now_ns();
            }
            return true;
        };
    });
    pair.connect();
    QuicStack second(make_config(make_identity("second")));
    REQUIRE(second.error().empty());
    Side second_side(second, Pair::kLink);
    const std::vector<std::byte> endpoint = bytes_of(address_of(*pair.server));
    REQUIRE(second.apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    Sink& sink = pair.server_side->sink;
    const std::size_t before = sink.event_delay_us.size();
    int sent = 0;
    std::uint64_t next = now_ns();
    const bool second_up = wait_until(
        [&] {
            // One event every 5 ms by the clock: a sleep of 5 ms can take 25 on a busy machine.
            for (; now_ns() >= next; next += 5000000)
                if (pair.client->send(Pair::kLink, std::span<const Record>(std::vector<Record>{event_record(1)})).accepted_records == 1) ++sent;
            pair.pump();
            second_side.pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return second_side.ups >= 1;
        },
        20000);
    REQUIRE(pair.wait([&] { return sink.event_delay_us.size() >= before + static_cast<std::size_t>(sent); }, 10000));
    const std::vector<std::uint32_t> during(sink.event_delay_us.begin() + static_cast<std::ptrdiff_t>(before), sink.event_delay_us.end());
    const double worst_ms = quantile(during, 1.0) / 1000.0;
    int arrived_while_hook_slept = 0;
    for (const auto& event : sink.event_times)
        if (event.second > slept_from.load() && event.second < slept_until.load()) ++arrived_while_hook_slept;
    std::printf("REACH slow_hook [%s] events=%zu worst_event_ms=%.1f arrived_while_hook_slept=%d hook_calls=%d second_errors=%d\n", profile().tag.c_str(), during.size(),
                worst_ms, arrived_while_hook_slept, calls.load(), second_side.errors);
    CHECK(second_up);
    CHECK(second_side.errors == 0);
    CHECK(arrived_while_hook_slept >= 10); // budget reach.slow_hook.arrived_while_slept
    CHECK(calls.load() == 2);
    CHECK(wait_until([&] { return pair.server->warning().find("key hook") != std::string::npos; }, 3000));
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

TEST_CASE("quic reach: a connection moves to a new path, keeps its session, leaves the old path, and the sockets the paths leave are closed") {
    Pair pair({}, [](QuicConfig& config) { config.listen = {"127.0.0.1:0"}; });
    pair.connect();
    const auto before = pair.client->link_stats(Pair::kLink);
    REQUIRE(before.has_value());
    const auto local_path = [&] { return pair.client->link_stats(Pair::kLink)->local_path; };
    const auto path_the_server_sees = [&] { return pair.server->link_stats(pair.server_side->link)->peer_path; };
    const auto starts_with = [](const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; };
    REQUIRE(pair.wait([&] { return starts_with(local_path(), "127.0.0.1:"); }, 5000));
    Record first = data_record(1, 1, 2 * kMiB);
    const SendResult sent_first = pair.client->send(Pair::kLink, std::span<const Record>(&first, 1));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent_first.first_id) != 0; }, 30000));

    REQUIRE(pair.client->migrate(Pair::kLink, "127.0.0.2"));
    const auto moved_to = [&] { return starts_with(local_path(), "127.0.0.2:") && starts_with(path_the_server_sees(), "127.0.0.2:"); };
    std::string socket_trace;
    std::size_t last_count = 0;
    const std::uint64_t asked_ns = now_ns();
    bool moved = pair.wait(
        [&] {
            const std::size_t count = pair.client->socket_stats().size();
            if (count != last_count) socket_trace += " " + std::to_string((now_ns() - asked_ns) / 1000000) + "ms:" + std::to_string(count) + "sockets";
            last_count = count;
            return moved_to();
        },
        1200);
    const auto describe = [&](QuicStack& stack, const std::string& peer_view) {
        std::string sockets;
        for (const QuicSocketStats& stats : stack.socket_stats())
            sockets += " [" + stats.local + (stats.listening ? " listening" : "") + " received=" + std::to_string(stats.datagrams_received) + " sent=" + std::to_string(stats.segments_sent) +
                       " send_errors=" + std::to_string(stats.send_errors) + " errno=" + std::to_string(stats.last_send_errno) + " icmp_reports=" +
                       std::to_string(stats.errors_received) + "]";
        return "sees " + peer_view + " sockets:" + sockets;
    };
    const auto seen = pair.client->link_stats(Pair::kLink);
    INFO("client local=" << seen->local_path << " peer=" << seen->peer_path << " probe_from=" << seen->last_probe_local << " probe_result=" << seen->last_probe_result << " migrations=" << seen->migrations << " switches="
                         << seen->path_switches << " deleted=" << seen->paths_deleted << " socket_trace:" << socket_trace << " sockets_closed=" << pair.client->totals().sockets_closed << " reaped_at_age_us=" << pair.client->totals().last_reaped_age_us << " reaped_sent=" << pair.client->totals().last_reaped_sent << " reaped_received=" << pair.client->totals().last_reaped_received << " client " << describe(*pair.client, seen->peer_path) << " server "
                         << describe(*pair.server, path_the_server_sees()));
    moved = moved || pair.wait(moved_to, 8800);
    REQUIRE(moved);
    const std::string new_path = local_path();
    const auto sent_by_address = [&](const char* prefix) {
        std::uint64_t total = 0;
        for (const QuicSocketStats& stats : pair.client->socket_stats())
            if (starts_with(stats.local, prefix)) total += stats.segments_sent;
        return total;
    };
    const std::uint64_t old_before = sent_by_address("127.0.0.1:");
    const std::uint64_t new_before = sent_by_address("127.0.0.2:");
    Record second = data_record(1, 1, 4 * kMiB);
    const SendResult sent_second = pair.client->send(Pair::kLink, std::span<const Record>(&second, 1));
    REQUIRE(pair.wait([&] { return pair.server_side->sink.done.count(sent_second.first_id) != 0; }, 30000));
    const std::uint64_t on_old = sent_by_address("127.0.0.1:") - old_before;
    const std::uint64_t on_new = sent_by_address("127.0.0.2:") - new_before;
    std::printf("REACH migrate [%s] packets_on_old_path=%llu packets_on_new_path=%llu\n", profile().tag.c_str(), static_cast<unsigned long long>(on_old),
                static_cast<unsigned long long>(on_new));
    CHECK(local_path() == new_path);
    CHECK(starts_with(path_the_server_sees(), "127.0.0.2:"));
    CHECK(on_new > 1000);
    CHECK(on_old <= 50);
    const auto after = pair.client->link_stats(Pair::kLink);
    REQUIRE(after.has_value());
    CHECK(after->connections == 1);
    CHECK(after->resumes_applied == 0);
    CHECK(after->own_epoch == before->own_epoch);
    CHECK(after->path_switches >= 1);
    CHECK(pair.client_side->downs == 0);
    CHECK(pair.server_side->downs == 0);
    CHECK(pair.server_side->sink.corrupt == 0);

    REQUIRE(pair.client->migrate(Pair::kLink, "127.0.0.3"));
    REQUIRE(pair.wait([&] { return starts_with(local_path(), "127.0.0.3:"); }, 10000));
    CHECK(pair.wait([&] { return pair.client->totals().sockets_closed >= 1; }, 15000));
    CHECK(pair.client_side->downs == 0);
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

namespace {

// The upper stack of one node that has several links: a reassembler and a sink for each.
struct Hub {
    struct Port {
        Port() : reassembler(reassembly_limits_for(limits(), 4 * kMiB, 16 * kMiB)) {}
        Reassembler reassembler;
        Sink sink;
    };

    explicit Hub(QuicStack& owner) : stack(owner) {}

    void pump() {
        std::array<LinkStatus, 32> statuses;
        for (;;) {
            const std::size_t count = stack.poll_status(statuses);
            for (std::size_t i = 0; i < count; ++i) {
                if (statuses[i].kind == LinkStatusKind::Candidate && !ports.count(statuses[i].link)) ports[statuses[i].link] = std::make_unique<Port>();
                if (statuses[i].kind == LinkStatusKind::Up) ++ups;
            }
            if (count < statuses.size()) break;
        }
        std::array<RecordFragment, 64> scratch;
        for (auto& entry : ports)
            for (;;) {
                const ReceiveResult result = receive_records(stack, entry.first, scratch, entry.second->reassembler, entry.second->sink);
                if (!result.fragments) break;
            }
    }

    LinkId inbound_link() const {
        for (const auto& entry : ports)
            if (QuicStack::is_inbound(entry.first)) return entry.first;
        return 0;
    }

    QuicStack& stack;
    std::map<LinkId, std::unique_ptr<Port>> ports;
    int ups = 0;
};

} // namespace

TEST_CASE("quic reach: two nodes dial each other over the same stack and every connection carries both ways") {
    QuicStack a(make_config(make_identity("node-a"), {"127.0.0.1:0"}));
    QuicStack b(make_config(make_identity("node-b"), {"127.0.0.1:0"}));
    REQUIRE(a.error().empty());
    REQUIRE(b.error().empty());
    Hub hub_a(a);
    Hub hub_b(b);
    const std::vector<std::byte> to_b = bytes_of(address_of(b));
    const std::vector<std::byte> to_a = bytes_of(address_of(a));
    REQUIRE(a.apply(LinkIntent{LinkIntentKind::Open, 1, std::span<const std::byte>(to_b)}) == IntentResult::Accepted);
    REQUIRE(b.apply(LinkIntent{LinkIntentKind::Open, 2, std::span<const std::byte>(to_a)}) == IntentResult::Accepted);
    const auto wait_both = [&](auto&& predicate, int timeout_ms) {
        return wait_until(
            [&] {
                hub_a.pump();
                hub_b.pump();
                return predicate();
            },
            timeout_ms);
    };
    REQUIRE(wait_both([&] { return hub_a.ups >= 2 && hub_b.ups >= 2; }, 20000));

    struct Flow {
        QuicStack* from;
        LinkId link;
        Hub* to;
        LinkId arrives_on;
        RecordId record = 0;
    };
    std::vector<Flow> flows{{&a, 1, &hub_b, hub_b.inbound_link()}, {&b, hub_b.inbound_link(), &hub_a, 1}, {&b, 2, &hub_a, hub_a.inbound_link()},
                            {&a, hub_a.inbound_link(), &hub_b, 2}};
    for (Flow& flow : flows) {
        Record record = data_record(7, 1, kMiB);
        const SendResult sent = flow.from->send(flow.link, std::span<const Record>(&record, 1));
        REQUIRE(sent.code == SendCode::Accepted);
        flow.record = sent.first_id;
        std::vector<Record> events;
        for (int i = 0; i < 10; ++i) events.push_back(event_record());
        REQUIRE(flow.from->send(flow.link, std::span<const Record>(events)).accepted_records == 10);
    }
    REQUIRE(wait_both(
        [&] {
            for (const Flow& flow : flows) {
                const Sink& sink = flow.to->ports.at(flow.arrives_on)->sink;
                if (sink.done.count(flow.record) == 0 || sink.event_delay_us.size() < 10) return false;
            }
            return true;
        },
        30000));
    for (const Flow& flow : flows) CHECK(flow.to->ports.at(flow.arrives_on)->sink.corrupt == 0);
}

// A notice at start would send a link the agent has just moved back to the system's source address (the move test in the iOS simulator, quic 50294876119).
TEST_CASE("quic reach: a stack that starts on a quiet network counts no network change: the system's first word is the network as it is") {
    QuicStack stack(make_config(make_identity("starter")));
    REQUIRE(stack.error().empty());
    const std::uint64_t started = now_ns();
    wait_until([&] { return now_ns() - started > 1000000000ull; }, 2000);
    CHECK(stack.totals().network_notices == 0);
}

// Linux's netlink or Apple's path monitor, whichever the platform layer watches: CI changes the machine's network once the test has written the file the variable names, as nothing short of root can.
TEST_CASE("quic reach: the system's own notice that the network changed reaches the loop") {
    const char* ready_file = std::getenv("DV_QUIC_NETWORK_CHANGE_READY");
    if (ready_file == nullptr) {
        MESSAGE("runs when CI changes the network after the test writes the file DV_QUIC_NETWORK_CHANGE_READY names");
        return;
    }
    QuicStack stack(make_config(make_identity("watcher")));
    REQUIRE(stack.error().empty());
    std::uint64_t seen = stack.totals().network_notices;
    std::uint64_t quiet_since = now_ns();
    wait_until( // The first notices describe the network as it is; the change is what comes after they stop.
        [&] {
            const std::uint64_t notices = stack.totals().network_notices;
            if (notices != seen) {
                seen = notices;
                quiet_since = now_ns();
            }
            return now_ns() - quiet_since > 2000000000ull;
        },
        30000);
    const std::uint64_t before = seen;
    if (FILE* ready = std::fopen(ready_file, "w")) std::fclose(ready);
    const std::uint64_t asked_at = now_ns();
    const bool noticed = wait_until([&] { return stack.totals().network_notices > before; }, 90000);
    std::printf("REACH network_notice [%s] notices_at_start=%llu notices_after=%llu noticed_after_ms=%.0f\n", profile().tag.c_str(), static_cast<unsigned long long>(before),
                static_cast<unsigned long long>(stack.totals().network_notices), double(now_ns() - asked_at) / 1e6);
    CHECK(noticed);
}

TEST_CASE("quic reach: socket buffers the system grants at less than asked are reported in one warning with both sizes") {
    constexpr std::uint64_t kAsked = 32u << 20;
    QuicConfig config = make_config(make_identity("big-buffer"), {"127.0.0.1:0"});
    config.socket_buffer_bytes = kAsked;
    QuicStack stack(std::move(config));
    REQUIRE(stack.error().empty());
    REQUIRE(wait_until([&] { return stack.totals().socket_receive_buffer > 0 && stack.totals().socket_send_buffer > 0; }, 3000));
    const std::uint64_t receive = stack.totals().socket_receive_buffer;
    const std::uint64_t send = stack.totals().socket_send_buffer;
    const bool short_of_asked = receive < kAsked || send < kAsked;
    CHECK(stack.warning().empty() == !short_of_asked);
    if (short_of_asked) {
        CHECK(stack.warning().find(std::to_string(kAsked) + " bytes asked for") != std::string::npos);
        CHECK(stack.warning().find(std::to_string(receive) + " granted to receive") != std::string::npos);
        CHECK(stack.warning().find(std::to_string(send) + " to send") != std::string::npos);
    }
}

TEST_CASE("quic reach: one stack sends bulk on eight links at once, and events stay first on every one") {
    constexpr int kPeers = 8;
    constexpr std::uint64_t kBulk = 16 * kMiB;
    QuicConfig hub_config = make_config(make_identity("hub"), {"127.0.0.1:0"});
    hub_config.limits.max_links = kPeers + 2;
    hub_config.limits.data.records_total = 512;
    hub_config.limits.data.bytes_total = 256 * kMiB;
    hub_config.limits.data.chunk_bytes_total = 512 * kMiB;
    hub_config.limits.events.records_total = 32768;
    hub_config.limits.events.bytes_total = 32 * kMiB;
    hub_config.limits.events.chunk_bytes_total = 64 * kMiB;
    QuicStack hub_stack(std::move(hub_config));
    REQUIRE(hub_stack.error().empty());
    Hub hub(hub_stack);

    struct Peer {
        std::unique_ptr<QuicStack> stack;
        std::unique_ptr<Side> side;
    };
    std::vector<Peer> peers;
    const std::vector<std::byte> endpoint = bytes_of(address_of(hub_stack));
    for (int i = 0; i < kPeers; ++i) {
        Peer peer;
        peer.stack = std::make_unique<QuicStack>(make_config(make_identity("peer-" + std::to_string(i))));
        REQUIRE(peer.stack->error().empty());
        peer.side = std::make_unique<Side>(*peer.stack, Pair::kLink);
        REQUIRE(peer.stack->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
        peers.push_back(std::move(peer));
    }
    const auto pump_all = [&] {
        hub.pump();
        for (Peer& peer : peers) peer.side->pump(4); // A few reads per peer per round, so one test thread reading eight links does not hold one link's events behind another's bulk.
    };
    REQUIRE(wait_until(
        [&] {
            pump_all();
            return hub.ups >= kPeers && hub.ports.size() == static_cast<std::size_t>(kPeers);
        },
        20000));
    const QuicTotals before = hub_stack.totals();
    for (const auto& entry : hub.ports) {
        Record record = data_record(1, 1, kBulk);
        REQUIRE(hub_stack.send(entry.first, std::span<const Record>(&record, 1)).code == SendCode::Accepted);
    }
    std::vector<std::uint64_t> finished_ns(kPeers, 0);
    std::vector<std::uint64_t> half_ns(kPeers, 0);
    std::uint64_t next_event = now_ns();
    const std::uint64_t started = now_ns();
    const bool done = wait_until(
        [&] {
            pump_all();
            if (now_ns() >= next_event) {
                for (const auto& entry : hub.ports) {
                    Record event = event_record(1);
                    hub_stack.send(entry.first, std::span<const Record>(&event, 1));
                }
                next_event += 5000000;
            }
            bool all = true;
            for (int i = 0; i < kPeers; ++i) {
                if (half_ns[i] == 0 && peers[i].side->sink.channel_bytes[1] >= kBulk / 2) half_ns[i] = now_ns();
                if (finished_ns[i] == 0 && peers[i].side->sink.channel_bytes[1] >= kBulk) finished_ns[i] = now_ns();
                all = all && finished_ns[i] != 0;
            }
            return all;
        },
        120000);
    const double seconds = double(now_ns() - started) / 1e9;
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    pump_all();
    const QuicTotals after = hub_stack.totals();
    const double bytes = double(kBulk) * kPeers;
    const double stack_cpu_us_per_kib = double(after.loop_cpu_ns - before.loop_cpu_ns) / 1000.0 / (bytes / 1024.0);
    double worst_p99 = 0;
    std::size_t fewest_events = SIZE_MAX;
    int late = 0;
    for (int i = 0; i < kPeers; ++i) {
        const Sink& sink = peers[i].side->sink;
        worst_p99 = std::max(worst_p99, quantile(sink.event_delay_us, 0.99));
        std::size_t before_half = 0;
        for (const auto& event : sink.event_times) {
            if (event.first < started || event.first >= half_ns[i]) continue;
            ++before_half;
            if (event.second > finished_ns[i]) ++late;
        }
        fewest_events = std::min(fewest_events, before_half);
    }
    std::uint64_t most_data_ahead = 0;
    for (const auto& entry : hub.ports) most_data_ahead = std::max(most_data_ahead, hub_stack.link_stats(entry.first)->data_ahead_of_event_max_bytes);
    std::printf("FIT hub [%s] links=%d goodput_mbit=%.0f event_p99_worst_us=%.0f events_before_half_fewest=%zu late=%d data_ahead_of_event_max_bytes=%llu hub_stack_cpu_us_per_kib=%.2f\n",
                profile().tag.c_str(), kPeers, bytes * 8 / seconds / 1e6, worst_p99, fewest_events, late, static_cast<unsigned long long>(most_data_ahead), stack_cpu_us_per_kib);
    CHECK(done);
    CHECK(fewest_events >= 10);
    CHECK(late == 0); // budget reach.hub.late_by_progress
    CHECK(most_data_ahead <= 1500); // budget reach.hub.data_ahead
    for (const Peer& peer : peers) CHECK(peer.side->sink.corrupt == 0);
}

TEST_CASE("quic reach: a key being reached needs no key hook, while a stranger is still refused by it") {
    QuicConfig listener_config = make_config(make_identity("reach-listener"), {"127.0.0.1:0"});
    listener_config.accept_peer = [](std::span<const std::byte>) { return false; };
    QuicStack listener(std::move(listener_config));
    QuicStack dialer(make_config(make_identity("reach-dialer"), {"127.0.0.1:0"}));
    QuicStack stranger(make_config(make_identity("reach-stranger")));
    REQUIRE(listener.error().empty());
    const LinkId dialing = QuicStack::reach_link(listener.key(), true);
    const LinkId taking = QuicStack::reach_link(dialer.key(), false);
    CHECK(!QuicStack::is_inbound(dialing));
    CHECK(QuicStack::is_inbound(taking));
    REQUIRE(listener.reach(dialer.key(), std::span<const std::string>(), false) == IntentResult::Accepted);
    const std::vector<std::string> at{address_of(listener)};
    REQUIRE(dialer.reach(listener.key(), at, true) == IntentResult::Accepted);
    Side dialer_side(dialer, dialing);
    Side listener_side(listener, taking);
    CHECK(wait_until(
        [&] {
            dialer_side.pump();
            listener_side.pump();
            return dialer_side.ups >= 1 && listener_side.ups >= 1;
        },
        10000));
    CHECK(dialer_side.errors == 0);
    CHECK(key_fingerprint(listener_side.peer_key) == dialer.key());

    Side stranger_side(stranger, 9);
    const std::vector<std::byte> endpoint = bytes_of(address_of(listener) + "#" + listener.key());
    REQUIRE(stranger.apply(LinkIntent{LinkIntentKind::Open, 9, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    REQUIRE(wait_until(
        [&] {
            stranger_side.pump();
            return stranger_side.errors >= 1;
        },
        15000));
    CHECK(stranger_side.last_error == LinkError::KeyProofFailed);
    CHECK(stranger_side.ups == 0);
    CHECK(dialer.reach(listener.key(), std::span<const std::string>(), true) == IntentResult::Rejected);
}

TEST_CASE("quic reach: the side that dials goes where it heard the peer's probes from, without waiting out an address that answers nothing") {
    const int hole = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in quiet{};
    quiet.sin_family = AF_INET;
    quiet.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(hole, reinterpret_cast<sockaddr*>(&quiet), sizeof(quiet)) == 0);
    socklen_t length = sizeof(quiet);
    ::getsockname(hole, reinterpret_cast<sockaddr*>(&quiet), &length);
    const std::string nothing_there = "127.0.0.1:" + std::to_string(ntohs(quiet.sin_port));

    QuicStack listener(make_config(make_identity("reach-listener"), {"127.0.0.1:0"}));
    QuicStack dialer(make_config(make_identity("reach-dialer"), {"127.0.0.1:0"}));
    const std::vector<std::string> dialer_at{address_of(dialer)};
    REQUIRE(listener.reach(dialer.key(), dialer_at, false) == IntentResult::Accepted);
    const std::vector<std::string> listener_at{nothing_there, address_of(listener)};
    const LinkId link = QuicStack::reach_link(listener.key(), true);
    REQUIRE(dialer.reach(listener.key(), listener_at, true) == IntentResult::Accepted);
    Side dialer_side(dialer, link);
    Side listener_side(listener, QuicStack::reach_link(dialer.key(), false));
    CHECK(wait_until(
        [&] {
            dialer_side.pump();
            listener_side.pump();
            return dialer_side.ups >= 1;
        },
        10000));
    const auto stats = dialer.link_stats(link);
    REQUIRE(stats);
    INFO(stats->path_history);
    CHECK(dialer_side.errors == 0);
    CHECK(stats->peer_path == address_of(listener));
    CHECK(listener.totals().probe_packets >= 1);
    CHECK(dialer.totals().probe_packets >= 1);
    ::close(hole);
}

TEST_CASE("quic reach: where a peer answers at two addresses the one that is named first is used, also when the other is heard a moment earlier") {
    QuicStack listener(make_config(make_identity("reach-listener"), {"127.0.0.1:0"}));
    QuicStack dialer(make_config(make_identity("reach-dialer")));
    UdpRelay first(address_of(listener)), second(address_of(listener));
    first.limit(100 << 20, std::chrono::milliseconds(40));
    second.limit(100 << 20, std::chrono::milliseconds(25));
    const std::vector<std::string> listener_at{first.address(), second.address()};
    const LinkId link = QuicStack::reach_link(listener.key(), true);
    REQUIRE(dialer.reach(listener.key(), listener_at, true) == IntentResult::Accepted);
    Side dialer_side(dialer, link);
    Side listener_side(listener, QuicStack::reach_link(dialer.key(), false));
    CHECK(wait_until(
        [&] {
            dialer_side.pump();
            listener_side.pump();
            return dialer_side.ups >= 1;
        },
        10000));
    const auto stats = dialer.link_stats(link);
    REQUIRE(stats);
    INFO(stats->path_history);
    CHECK(stats->peer_path == first.address());
}

TEST_CASE("quic reach: on a network with IPv6 only an IPv4 address is dialed where the system's resolver says it leads, also when the machine came there during a pause") {
    if (!has_ipv6_loopback()) {
        MESSAGE("this machine has no IPv6 loopback");
        return;
    }
    QuicStack listener(make_config(make_identity("reach-listener"), {"[::1]:0"}));
    const std::string at = address_of(listener);
    const std::vector<std::string> named{"127.0.0.1" + at.substr(at.rfind(':'))};
    const LinkId link = QuicStack::reach_link(listener.key(), true);
    std::vector<double> took;
    for (const char* name : {"reach-dialer", "reach-dialer-2", "reach-dialer-3"}) {
        std::atomic<bool> only_ipv6 = false;
        QuicConfig dialing = make_config(make_identity(name));
        dialing.resolve = [&](const std::string& host) { return std::vector<std::string>{only_ipv6 ? "::1" : host}; };
        QuicStack dialer(std::move(dialing));
        REQUIRE(dialer.reach(listener.key(), named, true) == IntentResult::Accepted);
        std::this_thread::sleep_for(std::chrono::milliseconds(300)); // More than one round of probes.
        dialer.pause();
        only_ipv6 = true;
        const auto back = std::chrono::steady_clock::now();
        dialer.unpause();
        Side dialer_side(dialer, link);
        Side listener_side(listener, QuicStack::reach_link(dialer.key(), false));
        CHECK(wait_until(
            [&] {
                dialer_side.pump();
                listener_side.pump();
                return dialer_side.ups >= 1;
            },
            10000));
        took.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - back).count());
        const auto stats = dialer.link_stats(link);
        REQUIRE(stats);
        CHECK(stats->peer_path == at);
    }
    const double fastest = *std::min_element(took.begin(), took.end());
    MESSAGE("up " << fastest << " ms after the pause");
    // It waits for no second round of probes, which come every 100 ms.
    if (kSlowdown == 1) CHECK(fastest < 100);
}

// Both stacks are stepped here, so what a link says is read before its stack's next pass.
TEST_CASE("quic reach: a link that comes up already says its peer's address") {
    QuicConfig listening = make_config(make_identity("reach-listener"), {"127.0.0.1:0"});
    QuicConfig dialing = make_config(make_identity("reach-dialer"), {"127.0.0.1:0"});
    listening.own_thread = dialing.own_thread = false;
    QuicStack listener(std::move(listening));
    QuicStack dialer(std::move(dialing));
    const std::vector<std::string> listener_at{address_of(listener)}, dialer_at{address_of(dialer)};
    REQUIRE(listener.reach(dialer.key(), dialer_at, false) == IntentResult::Accepted);
    REQUIRE(dialer.reach(listener.key(), listener_at, true) == IntentResult::Accepted);
    Side dialer_side(dialer, QuicStack::reach_link(listener.key(), true));
    Side listener_side(listener, QuicStack::reach_link(dialer.key(), false));
    bool dialer_up = false, listener_up = false;
    const auto look = [](QuicStack& stack, Side& side, const std::string& peer, bool& seen) {
        stack.step(std::chrono::microseconds(1000));
        side.pump();
        if (seen || !side.ups) return;
        seen = true;
        const auto stats = stack.link_stats(side.link);
        REQUIRE(stats);
        CHECK(stats->peer_path == peer);
    };
    CHECK(wait_until(
        [&] {
            look(dialer, dialer_side, listener_at.front(), dialer_up);
            look(listener, listener_side, dialer_at.front(), listener_up);
            return dialer_up && listener_up;
        },
        10000));
}

TEST_CASE("quic reach: a peer on another network version is turned away with both versions named, and the dialer keeps trying") {
    QuicConfig older = make_config(make_identity("reach-listener"), {"127.0.0.1:0"});
    older.board = 1;
    older.commit = "listener-commit";
    QuicStack listener(std::move(older));
    QuicConfig newer = make_config(make_identity("reach-dialer"));
    newer.board = 2;
    newer.network_version = kNetworkVersion + 1;
    newer.commit = "dialer-commit";
    QuicStack dialer(std::move(newer));
    const std::vector<std::string> at{address_of(listener)};
    const LinkId link = QuicStack::reach_link(listener.key(), true);
    REQUIRE(dialer.reach(listener.key(), at, true) == IntentResult::Accepted);
    Side dialer_side(dialer, link);
    Side listener_side(listener);
    REQUIRE(wait_until(
        [&] {
            dialer_side.pump();
            listener_side.pump();
            return dialer_side.errors >= 1;
        },
        15000));
    CHECK(dialer_side.last_error == LinkError::VersionMismatch);
    const auto stats = dialer.link_stats(link);
    REQUIRE(stats);
    CHECK(stats->last_failure == "the peer runs DaVinci network version " + std::to_string(kNetworkVersion) + ", commit listener-commit; this machine runs DaVinci network version " +
                                     std::to_string(kNetworkVersion + 1) + ", commit dialer-commit");
    const std::uint64_t sent = stats->packets_sent;
    CHECK(wait_until(
        [&] {
            dialer_side.pump();
            listener_side.pump();
            return dialer.link_stats(link)->packets_sent > sent + 2;
        },
        10000));
    CHECK(listener_side.ups == 0);
    CHECK(dialer_side.ups == 0);
}
