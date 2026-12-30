#include "resolver.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>

#include <algorithm>

#include "davinci/net/quic/udp.hpp"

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

Resolver::Resolver(HostResolver resolve) : resolve_(resolve ? std::move(resolve) : HostResolver(resolve_with_system)) {}

Resolver::~Resolver() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Resolver::submit(std::string host, Done done) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(Request{std::move(host), std::move(done)});
        if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
    }
    wake_.notify_one();
}

void Resolver::translate(const sockaddr_storage& address, std::function<void(const sockaddr_storage&)> found) {
    const std::string text = format_address(address);
    const std::size_t colon = text.rfind(':');
    submit(text.substr(0, colon), [port = text.substr(colon), found = std::move(found)](const std::vector<std::string>& known_as) {
        sockaddr_storage over_ipv6{};
        for (const std::string& host : known_as)
            if (parse_address("[" + host + "]" + port, over_ipv6)) found(over_ipv6);
    });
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
        request.done(resolve_(request.host));
    }
}

} // namespace dv::net::quic
