#pragma once
#include <sys/socket.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <vector>

// Messages between the tests and the process that runs code: a length, then as many bytes.
namespace test {

enum class Ask : uint8_t { Start, Call, Run, Files };

inline bool send_all(int fd, const void* data, size_t bytes) {
    auto* at = static_cast<const char*>(data);
    for (ssize_t sent; bytes; at += sent, bytes -= size_t(sent))
        if ((sent = send(fd, at, bytes, MSG_NOSIGNAL)) <= 0) return false;
    return true;
}
inline bool send_message(int fd, const std::vector<std::byte>& message) {
    const uint64_t bytes = message.size();
    return send_all(fd, &bytes, sizeof(bytes)) && send_all(fd, message.data(), message.size());
}

inline bool receive_all(int fd, void* data, size_t bytes) {
    auto* at = static_cast<char*>(data);
    for (ssize_t got; bytes; at += got, bytes -= size_t(got))
        if ((got = read(fd, at, bytes)) <= 0) return false;
    return true;
}
inline bool receive_message(int fd, std::vector<std::byte>& message) {
    uint64_t bytes = 0;
    if (!receive_all(fd, &bytes, sizeof(bytes))) return false;
    message.resize(size_t(bytes));
    return receive_all(fd, message.data(), message.size());
}

} // namespace test
