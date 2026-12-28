#pragma once
#include <sys/socket.h>
#include <sys/types.h>

#include <cstring>
#include <initializer_list>
#include <vector>

#include "davinci/process/fd.hpp"

// How a program gets a copy of the board: over the channel it was started with it sends one end of a socket, and on the other come the files to map.
namespace dv::python {

// The channel that dv.processes gives a program, and the variable that has its descriptor.
constexpr const char* kChannel = "davinci.board";
constexpr const char* kVariable = "DAVINCI_BOARD";
constexpr size_t kMostFiles = 2;

// One message with files, over a socket for packets.
inline bool send_files(int socket, const void* data, size_t size, std::initializer_list<int> files, int flags) {
    iovec part{const_cast<void*>(data), size};
    alignas(cmsghdr) char room[CMSG_SPACE(kMostFiles * sizeof(int))] = {};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = room;
    message.msg_controllen = CMSG_SPACE(files.size() * sizeof(int));
    cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(files.size() * sizeof(int));
    std::memcpy(CMSG_DATA(header), files.begin(), files.size() * sizeof(int));
    return ::sendmsg(socket, &message, flags | MSG_NOSIGNAL) == ssize_t(size);
}

// As recvmsg: the bytes that came, 0 when the other end is closed.
inline ssize_t receive_files(int socket, void* data, size_t size, std::vector<process::Fd>& files, int flags) {
    iovec part{data, size};
    alignas(cmsghdr) char room[CMSG_SPACE(kMostFiles * sizeof(int))] = {};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = room;
    message.msg_controllen = sizeof(room);
    const ssize_t came = ::recvmsg(socket, &message, flags | MSG_CMSG_CLOEXEC);
    if (came > 0) files = process::take_fds(message);
    return came;
}

} // namespace dv::python
