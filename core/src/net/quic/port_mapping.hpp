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
    std::string upnp_root_url; // The router's device description, if it was asked over UPnP.
};

// Keeps a UDP port mapping in the router, in a thread of its own: PCP or NAT-PMP through libpcpnatpmp, else UPnP IGD through miniupnpc; removes it when it ends.
class PortMapper {
public:
    PortMapper(const PortMappingConfig& config, std::uint16_t local_port);
    ~PortMapper();
    PortMapper(const PortMapper&) = delete;
    PortMapper& operator=(const PortMapper&) = delete;

    std::optional<MappedAddress> mapped() const;

    // The default route's gateway as text, or empty when there is none.
    static std::string default_gateway();

private:
    void run();
    void publish(std::optional<MappedAddress> value);
    void rest(std::uint32_t milliseconds) const;

    PortMappingConfig config_;
    std::uint16_t local_port_;
    mutable std::mutex mutex_;
    std::optional<MappedAddress> mapped_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
};

} // namespace dv::net::quic
