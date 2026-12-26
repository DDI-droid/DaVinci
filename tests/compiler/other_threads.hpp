#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

namespace test {

// Stands in for agents' model calls beside the compiler: threads that wait for a reply, read one as it streams in, or close a connection.
class OtherThreads {
public:
    OtherThreads();
    ~OtherThreads();

    uint64_t lines() const { return lines_; }
    // Lines lost or mixed up.
    uint64_t wrong() const { return wrong_; }
    uint64_t closed() const { return closed_; }
    // The longest from closing a connection until its other end was told.
    std::chrono::nanoseconds slowest_close() const { return std::chrono::nanoseconds(slowest_close_); }

private:
    void wait_for_reply(int fd);
    void read_reply(int fd);
    void write_replies();
    void close_connections();

    std::atomic<bool> done_{false};
    std::atomic<uint64_t> lines_{0}, wrong_{0}, closed_{0};
    std::atomic<int64_t> slowest_close_{0};
    // This process's ends of the replies.
    std::vector<int> silent_, streaming_;
    std::vector<std::thread> threads_;
};

} // namespace test
