#pragma once
#include <memory>
#include <string>

#include "davinci/sync.hpp"

// TCP links for development. The networking phase replaces the transport; the sync protocol stays the same.
namespace dv::sync {

// Connects to host:port within timeout_ms; nullptr on failure.
std::unique_ptr<Link> tcp_connect(const std::string& host, uint16_t port, int timeout_ms = 3000);

// A link whose peer leaves this much unsent is closed.
constexpr size_t kMaxUnsent = size_t(64) << 20;

class TcpListener {
public:
    // Listens on port (0 picks a free one); returns nullptr if it cannot.
    static std::unique_ptr<TcpListener> listen(uint16_t port, bool loopback_only = true);
    ~TcpListener();
    // A connection that is waiting, or nullptr. Never blocks.
    std::unique_ptr<Link> accept();
    uint16_t port() const { return port_; }

private:
    int fd_ = -1;
    uint16_t port_ = 0;
};

} // namespace dv::sync
