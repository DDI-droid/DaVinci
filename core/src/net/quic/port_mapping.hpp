#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "davinci/net/quic/quic_stack.hpp"

namespace dv::net::quic {

// What a router granted: the address and port that reach this machine's UDP port from outside.
struct MappedAddress {
    std::string address;
    std::uint16_t port = 0;
    std::uint32_t lifetime_seconds = 0;
};

// Asks the router for a UDP port mapping with PCP, and with NAT-PMP when the router only knows that, in a thread of its own.
class PortMapper {
public:
    PortMapper(const PortMappingConfig& config, std::uint16_t local_port);
    ~PortMapper();
    PortMapper(const PortMapper&) = delete;
    PortMapper& operator=(const PortMapper&) = delete;

    std::optional<MappedAddress> mapped() const;

    // One blocking exchange with a gateway, for the thread and for tests; false when the router does not answer or refuses.
    static bool request(const std::string& gateway, std::uint16_t gateway_port, std::uint16_t local_port, std::uint32_t lifetime_seconds,
                        std::uint32_t timeout_ms, MappedAddress& out);
    // The default route's gateway as text, or empty when there is none.
    static std::string default_gateway();

private:
    void run();

    PortMappingConfig config_;
    std::uint16_t local_port_;
    mutable std::mutex mutex_;
    std::optional<MappedAddress> mapped_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
};

} // namespace dv::net::quic
