#include "port_mapping.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>

namespace dv::net::quic {

namespace {

constexpr std::size_t kPcpPacket = 60;

void put16(std::uint8_t* out, std::uint16_t value) {
    out[0] = static_cast<std::uint8_t>(value >> 8);
    out[1] = static_cast<std::uint8_t>(value & 0xFF);
}

void put32(std::uint8_t* out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) out[i] = static_cast<std::uint8_t>((value >> (24 - 8 * i)) & 0xFF);
}

std::uint16_t get16(const std::uint8_t* in) { return static_cast<std::uint16_t>((in[0] << 8) | in[1]); }

std::uint32_t get32(const std::uint8_t* in) {
    return (std::uint32_t(in[0]) << 24) | (std::uint32_t(in[1]) << 16) | (std::uint32_t(in[2]) << 8) | std::uint32_t(in[3]);
}

std::string dotted(const std::uint8_t* four) {
    char text[32];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u", four[0], four[1], four[2], four[3]);
    return text;
}

// A connected UDP socket to the gateway, so replies from anyone else are never read.
struct Exchange {
    int fd = -1;
    sockaddr_in local{};

    Exchange(const std::string& gateway, std::uint16_t port) {
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_port = htons(port);
        if (::inet_pton(AF_INET, gateway.c_str(), &peer.sin_addr) != 1) return;
        fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        if (::connect(fd, reinterpret_cast<sockaddr*>(&peer), sizeof(peer)) != 0) {
            ::close(fd);
            fd = -1;
            return;
        }
        socklen_t length = sizeof(local);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length);
    }

    ~Exchange() {
        if (fd >= 0) ::close(fd);
    }

    // Sends the request and waits for a reply, resending with a growing delay until the time is up.
    ssize_t ask(const std::uint8_t* request, std::size_t size, std::uint8_t* reply, std::size_t reply_size, std::uint32_t timeout_ms) {
        std::uint32_t wait = std::max<std::uint32_t>(50, timeout_ms / 4);
        std::uint32_t spent = 0;
        while (spent < timeout_ms) {
            if (::send(fd, request, size, 0) < 0) return -1;
            pollfd poller{fd, POLLIN, 0};
            const std::uint32_t slice = std::min(wait, timeout_ms - spent);
            if (::poll(&poller, 1, static_cast<int>(slice)) > 0) return ::recv(fd, reply, reply_size, 0);
            spent += slice;
            wait *= 2;
        }
        return -1;
    }
};

bool request_pcp(Exchange& exchange, std::uint16_t local_port, std::uint32_t lifetime, std::uint32_t timeout_ms, MappedAddress& out, bool& unsupported) {
    std::uint8_t packet[kPcpPacket] = {};
    packet[0] = 2;
    packet[1] = 1;
    put32(packet + 4, lifetime);
    packet[18] = 0xFF;
    packet[19] = 0xFF;
    std::memcpy(packet + 20, &exchange.local.sin_addr, 4);
    std::random_device device;
    for (int i = 0; i < 3; ++i) put32(packet + 24 + 4 * i, device());
    packet[36] = 17;
    put16(packet + 40, local_port);
    put16(packet + 42, local_port);
    std::uint8_t reply[1100];
    const ssize_t size = exchange.ask(packet, sizeof(packet), reply, sizeof(reply), timeout_ms);
    if (size < 0) return false;
    if (size < 4 || reply[0] != 2) {
        unsupported = true;
        return false;
    }
    if (reply[3] == 1) {
        unsupported = true;
        return false;
    }
    if (size < static_cast<ssize_t>(kPcpPacket) || reply[1] != 0x81 || reply[3] != 0 || std::memcmp(reply + 24, packet + 24, 12) != 0) return false;
    out.port = get16(reply + 42);
    out.lifetime_seconds = get32(reply + 4);
    out.address = dotted(reply + 44 + 12);
    return true;
}

bool request_natpmp(Exchange& exchange, std::uint16_t local_port, std::uint32_t lifetime, std::uint32_t timeout_ms, MappedAddress& out) {
    const std::uint8_t address_request[2] = {0, 0};
    std::uint8_t reply[64];
    ssize_t size = exchange.ask(address_request, sizeof(address_request), reply, sizeof(reply), timeout_ms);
    if (size < 12 || reply[0] != 0 || reply[1] != 128 || get16(reply + 2) != 0) return false;
    const std::string external = dotted(reply + 8);
    std::uint8_t map_request[12] = {0, 1, 0, 0};
    put16(map_request + 4, local_port);
    put16(map_request + 6, local_port);
    put32(map_request + 8, lifetime);
    size = exchange.ask(map_request, sizeof(map_request), reply, sizeof(reply), timeout_ms);
    if (size < 16 || reply[0] != 0 || reply[1] != 129 || get16(reply + 2) != 0) return false;
    out.address = external;
    out.port = get16(reply + 10);
    out.lifetime_seconds = get32(reply + 12);
    return true;
}

} // namespace

bool PortMapper::request(const std::string& gateway, std::uint16_t gateway_port, std::uint16_t local_port, std::uint32_t lifetime_seconds,
                         std::uint32_t timeout_ms, MappedAddress& out) {
    Exchange exchange(gateway, gateway_port);
    if (exchange.fd < 0) return false;
    bool unsupported = false;
    if (request_pcp(exchange, local_port, lifetime_seconds, timeout_ms, out, unsupported)) return true;
    return request_natpmp(exchange, local_port, lifetime_seconds, timeout_ms, out);
}

std::string PortMapper::default_gateway() {
    std::ifstream routes("/proc/net/route");
    std::string line;
    std::getline(routes, line);
    while (std::getline(routes, line)) {
        std::istringstream fields(line);
        std::string interface_name;
        std::string destination;
        std::string gateway;
        if (!(fields >> interface_name >> destination >> gateway) || destination != "00000000") continue;
        const std::uint32_t value = static_cast<std::uint32_t>(std::stoul(gateway, nullptr, 16));
        const std::uint8_t bytes[4] = {static_cast<std::uint8_t>(value & 0xFF), static_cast<std::uint8_t>((value >> 8) & 0xFF),
                                       static_cast<std::uint8_t>((value >> 16) & 0xFF), static_cast<std::uint8_t>(value >> 24)};
        return dotted(bytes);
    }
    return {};
}

PortMapper::PortMapper(const PortMappingConfig& config, std::uint16_t local_port) : config_(config), local_port_(local_port) {
    thread_ = std::thread([this] { run(); });
}

PortMapper::~PortMapper() {
    stopping_ = true;
    if (thread_.joinable()) thread_.join();
}

std::optional<MappedAddress> PortMapper::mapped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mapped_;
}

void PortMapper::run() {
    const std::string gateway = config_.gateway.empty() ? default_gateway() : config_.gateway;
    if (gateway.empty()) return;
    while (!stopping_) {
        MappedAddress result;
        std::uint32_t renew_seconds = 30;
        if (request(gateway, config_.gateway_port, local_port_, config_.lifetime_seconds, 1000, result)) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                mapped_ = result;
            }
            renew_seconds = std::max<std::uint32_t>(1, result.lifetime_seconds / 2);
        }
        for (std::uint32_t slept_ms = 0; slept_ms < renew_seconds * 1000 && !stopping_; slept_ms += 50) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

} // namespace dv::net::quic
