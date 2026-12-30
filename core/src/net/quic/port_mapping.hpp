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
    std::string address; // As an endpoint has it, IPv6 in brackets.
    std::uint16_t port = 0;
    std::uint32_t lifetime_seconds = 0;
    std::string upnp_root_url; // The router's device description, if it was asked over UPnP.
};

// Keeps a UDP port mapping in the router and an opening in its IPv6 firewall, each in a thread of its own: PCP or NAT-PMP through libpcpnatpmp, else UPnP IGD through miniupnpc; removes them when it ends.
class PortMapper {
public:
    PortMapper(const PortMappingConfig& config, std::uint16_t local_port);
    ~PortMapper();
    PortMapper(const PortMapper&) = delete;
    PortMapper& operator=(const PortMapper&) = delete;

    std::optional<MappedAddress> mapped() const;
    // This machine's own IPv6 address, once the router lets others in there.
    std::optional<MappedAddress> opened() const;

    // The default route's gateway as text, or empty when there is none.
    static std::string default_gateway();

private:
    void run(bool ipv6);
    void publish(bool ipv6, std::optional<MappedAddress> value);
    void rest(std::uint32_t milliseconds) const;

    PortMappingConfig config_;
    std::uint16_t local_port_;
    mutable std::mutex mutex_;
    std::optional<MappedAddress> mapped_, opened_;
    std::atomic<bool> stopping_{false};
    std::thread over_ipv4_, over_ipv6_;
};

} // namespace dv::net::quic
