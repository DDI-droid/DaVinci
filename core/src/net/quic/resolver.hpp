#pragma once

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
    using Done = std::function<void(std::uint64_t link, std::uint64_t ticket, std::vector<std::string> addresses)>;

    Resolver(HostResolver resolve, Done done);
    ~Resolver();
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    void submit(std::uint64_t link, std::uint64_t ticket, std::string host);

private:
    struct Request {
        std::uint64_t link = 0;
        std::uint64_t ticket = 0;
        std::string host;
    };

    void run();

    HostResolver resolve_;
    Done done_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Request> queue_;
    bool stopping_ = false;
    std::thread thread_;
};

} // namespace dv::net::quic
