#include "other_threads.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <stdexcept>
#include <string>

namespace test {

namespace {

constexpr int kEach = 8;

struct Connection {
    int ends[2];
    Connection() {
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) throw std::runtime_error("no socket");
    }
};

} // namespace

OtherThreads::OtherThreads() {
    for (int i = 0; i < kEach; ++i) {
        const Connection silent, streaming;
        silent_.push_back(silent.ends[0]);
        streaming_.push_back(streaming.ends[0]);
        threads_.emplace_back([this, fd = silent.ends[1]] { wait_for_reply(fd); });
        threads_.emplace_back([this, fd = streaming.ends[1]] { read_reply(fd); });
    }
    threads_.emplace_back([this] { close_connections(); });
    threads_.emplace_back([this] { write_replies(); });
}

OtherThreads::~OtherThreads() {
    done_ = true;
    // The writer ends first, then what is closed tells the readers.
    threads_.back().join();
    threads_.pop_back();
    for (int fd : silent_) close(fd);
    for (int fd : streaming_) close(fd);
    for (std::thread& t : threads_) t.join();
}

// In one system call for as long as the reply takes.
void OtherThreads::wait_for_reply(int fd) {
    char c;
    if (read(fd, &c, 1) != 0) ++wrong_;
    close(fd);
}

// Lines numbered from 0, put together from whatever each read brings.
void OtherThreads::read_reply(int fd) {
    std::string text;
    char chunk[777];
    uint64_t next = 0;
    for (ssize_t n; (n = read(fd, chunk, sizeof(chunk))) > 0;) {
        text.append(chunk, size_t(n));
        for (size_t end; (end = text.find('\n')) != std::string::npos; text.erase(0, end + 1)) {
            if (text.substr(0, end) != "data: " + std::to_string(next++)) ++wrong_;
            ++lines_;
        }
    }
    if (!text.empty()) ++wrong_;
    close(fd);
}

void OtherThreads::write_replies() {
    for (uint64_t n = 0; !done_; ++n) {
        const std::string line = "data: " + std::to_string(n) + "\n";
        for (int fd : streaming_)
            if (send(fd, line.data(), line.size(), MSG_NOSIGNAL) != ssize_t(line.size())) ++wrong_;
        if (n % 10 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

void OtherThreads::close_connections() {
    while (!done_) {
        const Connection c;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const auto from = std::chrono::steady_clock::now();
        close(c.ends[0]);
        pollfd told{c.ends[1], POLLIN, 0};
        poll(&told, 1, -1);
        const std::chrono::nanoseconds took = std::chrono::steady_clock::now() - from;
        slowest_close_ = std::max<int64_t>(slowest_close_, took.count());
        close(c.ends[1]);
        ++closed_;
    }
}

} // namespace test
