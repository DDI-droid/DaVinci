#include "davinci/process/hook.hpp"

#include <fcntl.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "davinci/process/launch.hpp"

namespace dv::process::hook {

namespace {

// Room for one fd more than a Connect may carry, so extra fds show instead of being cut off silently.
constexpr size_t kControlFds = 2;

bool is_unix_seqpacket(int fd) {
    int type = 0, domain = 0;
    socklen_t len = sizeof(type);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0) return false;
    len = sizeof(domain);
    if (::getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) != 0) return false;
    return type == SOCK_SEQPACKET && domain == AF_UNIX;
}

bool set_nonblocking(int fd) {
    int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

} // namespace

void add(LaunchSpec& spec, const std::string& manifest) {
    spec.preload.push_back({PreloadKind::VulkanLayer, manifest, kLayerName});
    spec.channels.push_back({kChannelName, kChannelEnv, ChannelKind::Packets});
}

std::optional<Fd> accept(int channel, std::string* error) {
    char packet[sizeof(Connect) + 1];
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kControlFds)] = {};
    iovec iov{packet, sizeof(packet)};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    ssize_t n = ::recvmsg(channel, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return std::nullopt;
    int failure = errno;
    std::vector<Fd> fds = take_fds(msg);
    std::string why;
    display::Header h{};
    if (n > 0) std::memcpy(&h, packet, std::min(size_t(n), sizeof(h)));
    if (n < 0) why = std::string("cannot read the hook channel: ") + std::strerror(failure);
    else if (n == 0) why = "the app closed the hook channel";
    else if (msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) why = "connect message cut short";
    else if (size_t(n) != sizeof(Connect) || h.kind != display::Kind::Connect || h.size != sizeof(Connect)) {
        why = "not a connect message";
    } else if (fds.size() != 1) why = "a connect message carries one fd";
    else if (!is_unix_seqpacket(fds[0].get())) why = "a connection must be a Unix packet socket";
    else if (!set_nonblocking(fds[0].get())) why = std::string("cannot make the connection non-blocking: ") + std::strerror(errno);
    else return std::move(fds[0]);
    if (error) *error = why;
    return std::nullopt;
}

} // namespace dv::process::hook
