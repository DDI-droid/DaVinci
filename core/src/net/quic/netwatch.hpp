#pragma once

#include <sys/socket.h>

#include <memory>

namespace dv::net::quic {

// Tells when the system's addresses, links or routes change, so connections can follow the network instead of waiting to time out.
class NetWatch {
public:
    static std::unique_ptr<NetWatch> open();
    ~NetWatch();
    NetWatch(const NetWatch&) = delete;
    NetWatch& operator=(const NetWatch&) = delete;

    int fd() const { return fd_; }
    // Reads the change notices that are waiting; true when there was one.
    bool drain();
    // The source address the system would use to reach the peer now, without sending anything; false when it has no route.
    static bool source_for(const sockaddr_storage& peer, sockaddr_storage& source);

private:
    NetWatch() = default;

    int fd_ = -1;
};

} // namespace dv::net::quic
