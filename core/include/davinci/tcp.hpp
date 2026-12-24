#pragma once
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// TCP links the iPad app still uses until it moves to the network at N7, when they go.
namespace dv::sync {

class Link {
public:
    virtual ~Link() = default;
    virtual bool send(const std::byte* p, size_t n) = 0;
    virtual void recv(std::vector<std::byte>& into) = 0;
    // At most `most` bytes, where the transport can leave the rest waiting.
    virtual void recv_upto(std::vector<std::byte>& into, size_t) { recv(into); }
    virtual bool up() const = 0;
    virtual void close() = 0;
    // A descriptor that polls readable on arrival, or -1 for a link that calls on_arrival.
    virtual int fd() const { return -1; }
    // Called on the sending side's thread after data arrives, for links without a descriptor.
    virtual void on_arrival(std::function<void()>) {}
    // Bytes accepted by send that have not reached the network yet.
    virtual size_t unsent() const { return 0; }
    // The cap on unsent bytes, past which the link closes.
    virtual void limit(size_t) {}
};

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
