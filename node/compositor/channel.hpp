#pragma once
#include <cstddef>
#include <functional>
#include <vector>

namespace dv::compositor {

// The compositor's end of the node's display channel: packets out with fds, packets in.
class Channel {
public:
    // Takes the fd the node handed over, if any; the app never inherits it.
    bool open_from_environment();
    bool connected() const { return fd_ >= 0; }
    int fd() const { return fd_; }

    bool send(const void* packet, size_t size, const std::vector<int>& fds = {}) const;
    template <class M>
    bool send(const M& message, const std::vector<int>& fds = {}) const {
        return send(&message, sizeof(message), fds);
    }

    // Hands every waiting packet to handle; false once the node has closed the channel.
    bool drain(const std::function<void(const char* packet, size_t size)>& handle) const;

private:
    int fd_ = -1;
};

} // namespace dv::compositor
