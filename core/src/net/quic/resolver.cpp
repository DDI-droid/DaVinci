#include "resolver.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>

#include <algorithm>

namespace dv::net::quic {

std::vector<std::string> resolve_with_system(const std::string& host) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_ADDRCONFIG;
    addrinfo* found = nullptr;
    std::vector<std::string> out;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0 || found == nullptr) return out;
    for (const addrinfo* entry = found; entry != nullptr; entry = entry->ai_next) {
        char text[INET6_ADDRSTRLEN] = {};
        const void* raw = entry->ai_family == AF_INET ? static_cast<const void*>(&reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr)
                                                       : static_cast<const void*>(&reinterpret_cast<const sockaddr_in6*>(entry->ai_addr)->sin6_addr);
        if (entry->ai_family != AF_INET && entry->ai_family != AF_INET6) continue;
        if (::inet_ntop(entry->ai_family, raw, text, sizeof(text)) == nullptr) continue;
        if (std::find(out.begin(), out.end(), text) == out.end()) out.emplace_back(text);
    }
    ::freeaddrinfo(found);
    return out;
}

Resolver::Resolver(HostResolver resolve, Done done) : resolve_(resolve ? std::move(resolve) : HostResolver(resolve_with_system)), done_(std::move(done)) {
    thread_ = std::thread([this] { run(); });
}

Resolver::~Resolver() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Resolver::submit(std::uint64_t link, std::uint64_t ticket, std::string host) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(Request{link, ticket, std::move(host)});
    }
    wake_.notify_one();
}

void Resolver::run() {
    for (;;) {
        Request request;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) return;
            request = std::move(queue_.front());
            queue_.pop_front();
        }
        done_(request.link, request.ticket, resolve_(request.host));
    }
}

} // namespace dv::net::quic
