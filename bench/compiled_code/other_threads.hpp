#pragma once
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include "code.hpp"

// Stands in for agents' model calls beside the compiler: threads waiting for a reply, threads reading one as it streams in, and connections closing.
namespace code {

class OtherThreads {
public:
    struct Seen {
        uint64_t lines = 0, wrong = 0, closed = 0;
        // From closing a connection until its other end was told.
        double slowest_close_ms = 0;
    };

    OtherThreads() {
        for (int i = 0; i < kEach; ++i) {
            std::thread([this] { wait_for_reply(); }).detach();
            int ends[2];
            open(ends);
            writes_to_[i] = ends[0];
            std::thread([this, fd = ends[1]] { read_reply(fd); }).detach();
        }
        std::thread([this] { write_replies(); }).detach();
        std::thread([this] { close_connections(); }).detach();
    }

    Seen seen() const { return {lines_, wrong_, closed_, double(slowest_close_ns_.load()) / 1e6}; }

private:
    static constexpr int kEach = 8;

    static void open(int (&ends)[2]) {
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0) fail("no socket");
    }

    // In one system call for as long as the process lives.
    void wait_for_reply() {
        int ends[2];
        open(ends);
        char c;
        if (read(ends[1], &c, 1) != 1) ++wrong_;
    }

    // Lines numbered from 0, put together from whatever each read brings.
    void read_reply(int fd) {
        std::string text;
        std::vector<std::string> reply;
        char chunk[777];
        for (uint64_t next = 0;;) {
            ssize_t n = read(fd, chunk, sizeof(chunk));
            if (n <= 0) {
                ++wrong_;
                return;
            }
            text.append(chunk, size_t(n));
            for (size_t end; (end = text.find('\n')) != std::string::npos; text.erase(0, end + 1)) {
                reply.push_back(text.substr(0, end));
                if (std::strtoull(reply.back().c_str(), nullptr, 10) != next++) ++wrong_;
                ++lines_;
            }
            if (reply.size() > 1000) reply.clear();
        }
    }

    void write_replies() {
        for (uint64_t n = 0;; ++n) {
            char line[128];
            int length = std::snprintf(line, sizeof(line), "%llu data: {\"text\": \"%.3f\"}\n", static_cast<unsigned long long>(n), double(n) / 7);
            for (int fd : writes_to_)
                if (send(fd, line, size_t(length), MSG_NOSIGNAL) != length) ++wrong_;
            if (n % 10 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }

    void close_connections() {
        for (;;) {
            int ends[2];
            open(ends);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            uint64_t from = now_ns();
            close(ends[0]);
            pollfd told{ends[1], POLLIN, 0};
            poll(&told, 1, -1);
            slowest_close_ns_ = std::max<uint64_t>(slowest_close_ns_, now_ns() - from);
            close(ends[1]);
            ++closed_;
        }
    }

    int writes_to_[kEach] = {};
    std::atomic<uint64_t> lines_{0}, wrong_{0}, closed_{0}, slowest_close_ns_{0};
};

} // namespace code
