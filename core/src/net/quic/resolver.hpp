#pragma once

#include <sys/socket.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "davinci/net/quic/quic_stack.hpp"

namespace dv::net::quic {

// The addresses of a host name as numeric text, asked of the system's resolver; empty when the name does not resolve.
std::vector<std::string> resolve_with_system(const std::string& host);

// Resolves host names in a thread of its own, so a slow name server never holds the network loop.
class Resolver {
public:
    // Called on the resolver's thread.
    using Done = std::function<void(std::vector<std::string> addresses)>;

    explicit Resolver(HostResolver resolve);
    ~Resolver();
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    void submit(std::string host, Done done);
    // Names the IPv6 address that leads to an IPv4 one, on a network with IPv6 only that translates; nothing on any other.
    void translate(const sockaddr_storage& address, std::function<void(const sockaddr_storage&)> found);

private:
    struct Request {
        std::string host;
        Done done;
    };

    void run();

    HostResolver resolve_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Request> queue_;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace dv::net::quic
