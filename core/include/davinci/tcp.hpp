#pragma once
#include <memory>
#include <string>

#include "davinci/sync.hpp"

// TCP links for development, until the networking phase replaces the transport, not the protocol.
namespace dv::sync {

constexpr int kConnectTimeoutMs = 3000;

// Connects to host:port within timeout_ms, or returns nullptr.
std::unique_ptr<Link> tcp_connect(const std::string& host, uint16_t port, int timeout_ms = kConnectTimeoutMs);

class TcpListener {
public:
    // Listens on port, 0 picking a free one, or returns nullptr.
    static std::unique_ptr<TcpListener> listen(uint16_t port, bool loopback_only = true);
    ~TcpListener();
    // A waiting connection or nullptr, without blocking.
    std::unique_ptr<Link> accept();
    uint16_t port() const { return port_; }

private:
    int fd_ = -1;
    uint16_t port_ = 0;
};

} // namespace dv::sync
