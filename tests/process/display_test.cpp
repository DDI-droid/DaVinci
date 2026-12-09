// The node's side of the display channel: frames from a compositor are checked before anything maps them.
#include <doctest/doctest.h>

#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>

#include "davinci/process/display.hpp"

using namespace dv::process;
using namespace dv::process::display;

namespace {

constexpr uint32_t kWidth = 64, kHeight = 32;

struct Pair {
    Fd node, compositor;
    Pair() {
        int sv[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
        node.reset(sv[0]);
        compositor.reset(sv[1]);
    }
};

Fd memory(size_t size) {
    Fd fd(::memfd_create("dv-display-test", MFD_CLOEXEC));
    REQUIRE(::ftruncate(fd.get(), off_t(size)) == 0);
    return fd;
}

Frame good_frame() {
    Frame f;
    f.sequence = 1;
    f.width = kWidth;
    f.height = kHeight;
    f.format = kFormats[0];
    f.planes = 1;
    f.strides[0] = kWidth * kBytesPerPixel;
    f.shared_memory = 1;
    return f;
}

void send_raw(int fd, const void* data, size_t size, const std::vector<int>& fds) {
    iovec iov{const_cast<void*>(data), size};
    char control[CMSG_SPACE(sizeof(int) * kMaxPlanes)] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (!fds.empty()) {
        msg.msg_control = control;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * fds.size());
        cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
        std::memcpy(CMSG_DATA(c), fds.data(), sizeof(int) * fds.size());
    }
    REQUIRE(::sendmsg(fd, &msg, 0) == ssize_t(size));
}

std::string rejection(const Frame& f, const std::vector<int>& fds, size_t size = sizeof(Frame)) {
    Pair p;
    send_raw(p.compositor.get(), &f, size, fds);
    std::string error;
    auto r = receive_frame(p.node.get(), &error);
    CHECK_FALSE(r);
    return error;
}

} // namespace

TEST_CASE("display: a frame whose buffer holds it is accepted with its fd") {
    Pair p;
    Fd buffer = memory(size_t(kWidth) * kBytesPerPixel * kHeight);
    Frame f = good_frame();
    send_raw(p.compositor.get(), &f, sizeof(f), {buffer.get()});
    std::string error;
    auto r = receive_frame(p.node.get(), &error);
    REQUIRE_MESSAGE(r, error);
    CHECK(r->frame.width == kWidth);
    CHECK(r->fds.size() == 1);
    CHECK_FALSE(receive_frame(p.node.get(), &error));
}

TEST_CASE("display: forged frames are refused before anything maps them") {
    Fd small = memory(kWidth);
    Fd right = memory(size_t(kWidth) * kBytesPerPixel * kHeight);
    int pipe_fds[2];
    REQUIRE(::pipe(pipe_fds) == 0);
    Fd pipe_read(pipe_fds[0]), pipe_write(pipe_fds[1]);

    CHECK(rejection(good_frame(), {small.get()}) == "frame buffer smaller than the frame");
    CHECK(rejection(good_frame(), {pipe_read.get()}) == "frame fd is not the buffer it claims");
    CHECK(rejection(good_frame(), {}) == "frame planes do not match its fds");
    Frame dmabuf = good_frame();
    dmabuf.shared_memory = 0;
    CHECK(rejection(dmabuf, {right.get()}) == "frame fd is not the buffer it claims");
    Frame huge = good_frame();
    huge.width = kMaxDimension + 1;
    CHECK(rejection(huge, {right.get()}) == "frame size out of range");
    Frame odd = good_frame();
    odd.format = fourcc('N', 'V', '1', '2');
    CHECK(rejection(odd, {right.get()}) == "unknown frame format");
    Frame narrow = good_frame();
    narrow.strides[0] = kWidth;
    CHECK(rejection(narrow, {right.get()}) == "frame stride too small");
    Frame damage = good_frame();
    damage.damage_width = int32_t(kWidth) + 1;
    CHECK(rejection(damage, {right.get()}) == "frame damage outside the frame");
    CHECK(rejection(good_frame(), {right.get()}, sizeof(Frame) - 1) == "message is not a frame");
}
