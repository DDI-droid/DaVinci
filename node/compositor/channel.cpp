#include "channel.hpp"

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

#include "davinci/process/display.hpp"

namespace dv::compositor {

namespace display = dv::process::display;

bool Channel::open_from_environment() {
    const char* fd = std::getenv(display::kChannelEnv);
    if (!fd) return true;
    fd_ = std::atoi(fd);
    unsetenv(display::kChannelEnv);
    return fcntl(fd_, F_SETFD, FD_CLOEXEC) == 0;
}

bool Channel::send(const void* packet, size_t size, const std::vector<int>& fds) const {
    if (fd_ < 0 || fds.size() > display::kMaxPlanes) return false;
    iovec iov{const_cast<void*>(packet), size};
    char control[CMSG_SPACE(sizeof(int) * display::kMaxPlanes)] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (!fds.empty()) {
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * fds.size());
        cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
        std::memcpy(CMSG_DATA(cmsg), fds.data(), sizeof(int) * fds.size());
    }
    return sendmsg(fd_, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(size);
}

bool Channel::drain(const std::function<void(const char*, size_t)>& handle) const {
    char packet[display::kMaxMessage];
    for (;;) {
        ssize_t n = recv(fd_, packet, sizeof(packet), MSG_DONTWAIT);
        if (n == 0) return false;
        if (n < 0) return true;
        handle(packet, size_t(n));
    }
}

} // namespace dv::compositor
