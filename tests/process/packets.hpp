#pragma once
// What tests send on a program's channels: packets with fds, and dmabufs of their own.
#include <doctest/doctest.h>

#include <fcntl.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <vector>

#include "davinci/process/fd.hpp"

namespace dv::process::test {

inline void send_packet(int socket, const void* data, size_t size, const std::vector<int>& fds) {
    std::vector<char> control(CMSG_SPACE(sizeof(int) * fds.size()));
    iovec iov{const_cast<void*>(data), size};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (!fds.empty()) {
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();
        cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
        std::memcpy(CMSG_DATA(c), fds.data(), sizeof(int) * fds.size());
    }
    REQUIRE(::sendmsg(socket, &msg, MSG_NOSIGNAL) == ssize_t(size));
}

constexpr size_t kDmabufBytes = 1 << 16;

// A dmabuf of this process's own memory, or nothing where the machine makes none; with DV_REQUIRE_VKHOOK set, it does.
inline Fd dmabuf() {
    const Fd maker(::open("/dev/udmabuf", O_RDWR | O_CLOEXEC));
    if (!maker) {
        REQUIRE_FALSE(std::getenv("DV_REQUIRE_VKHOOK"));
        return {};
    }
    const Fd memory(::memfd_create("dv-dmabuf-test", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    REQUIRE(::ftruncate(memory.get(), off_t(kDmabufBytes)) == 0);
    REQUIRE(::fcntl(memory.get(), F_ADD_SEALS, F_SEAL_SHRINK) == 0);
    udmabuf_create create{};
    create.memfd = uint32_t(memory.get());
    create.flags = UDMABUF_FLAGS_CLOEXEC;
    create.size = kDmabufBytes;
    Fd made(::ioctl(maker.get(), UDMABUF_CREATE, &create));
    REQUIRE(made);
    return made;
}

} // namespace dv::process::test
