#include "davinci/process/display.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace dv::process::display {

namespace {

constexpr const char* kDmabufLink = "/dmabuf:";
constexpr size_t kLinkMax = 64;

bool known_format(uint32_t format) {
    return std::find(std::begin(kFormats), std::end(kFormats), format) != std::end(kFormats);
}

// The bytes behind an fd, if it is the kind of buffer the frame says it is.
std::optional<uint64_t> buffer_size(int fd, bool shared_memory) {
    if (shared_memory) {
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
        return uint64_t(st.st_size);
    }
    char link[kLinkMax] = {};
    std::string path = "/proc/self/fd/" + std::to_string(fd);
    if (::readlink(path.c_str(), link, sizeof(link) - 1) <= 0 || std::strncmp(link, kDmabufLink, std::strlen(kDmabufLink)) != 0) {
        return std::nullopt;
    }
    off_t end = ::lseek(fd, 0, SEEK_END);
    if (end < 0) return std::nullopt;
    return uint64_t(end);
}

std::optional<std::string> check(const ReceivedFrame& r) {
    const Frame& f = r.frame;
    if (f.header.kind != Kind::Frame || f.header.size != sizeof(Frame)) return "not a frame";
    if (f.width == 0 || f.height == 0 || f.width > kMaxDimension || f.height > kMaxDimension) return "frame size out of range";
    if (!known_format(f.format)) return "unknown frame format";
    if (f.planes != 1 || r.fds.size() != f.planes) return "frame planes do not match its fds";
    uint64_t row = uint64_t(f.width) * kBytesPerPixel;
    if (f.strides[0] < row) return "frame stride too small";
    auto size = buffer_size(r.fds[0].get(), f.shared_memory != 0);
    if (!size) return "frame fd is not the buffer it claims";
    if (uint64_t(f.offsets[0]) + uint64_t(f.strides[0]) * f.height > *size) return "frame buffer smaller than the frame";
    bool damage_inside = f.damage_x >= 0 && f.damage_y >= 0 && f.damage_width >= 0 && f.damage_height >= 0 &&
                         uint64_t(f.damage_x) + uint64_t(f.damage_width) <= f.width &&
                         uint64_t(f.damage_y) + uint64_t(f.damage_height) <= f.height;
    if (!damage_inside) return "frame damage outside the frame";
    return std::nullopt;
}

} // namespace

std::optional<ReceivedFrame> receive_frame(int channel, std::string* error) {
    ReceivedFrame r;
    char control[CMSG_SPACE(sizeof(int) * kMaxPlanes)] = {};
    iovec iov{&r.frame, sizeof(r.frame)};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    ssize_t n = ::recvmsg(channel, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return std::nullopt;
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; ++i) {
            int fd;
            std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
            r.fds.emplace_back(fd);
        }
    }
    std::optional<std::string> why;
    if (n == 0) why = "the compositor closed the channel";
    else if (n != ssize_t(sizeof(Frame))) why = "message is not a frame";
    else if (msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) why = "frame message cut short";
    else why = check(r);
    if (!why) return r;
    if (error) *error = *why;
    return std::nullopt;
}

} // namespace dv::process::display
