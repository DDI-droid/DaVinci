#pragma once

#include <time.h>

#include <atomic>
#include <cstdint>
#include <memory>

// The parts of the loop each system does its own way: the wait (epoll on Linux, kqueue on Apple), the system's notice that the network changed (netlink on Linux, Network.framework's path monitor on Apple), the loop thread's name and its CPU clock. The sockets' own calls are in udp_linux.cpp and udp_apple.cpp.
namespace dv::net::quic {

// What one wait saw on a socket.
struct SocketReady {
    int fd = -1;
    bool readable = false;
    bool writable = false;
    bool errors = false; // Reports from the network wait in the socket's error queue (Linux only).
};

// What one wait saw besides the sockets.
struct LoopWoken {
    bool woken = false;   // Another thread called wake().
    bool network = false; // The system reported a change in its addresses, links or routes.
};

class Poller {
public:
    static constexpr int kMaxReady = 16;

    // Null when the system refuses. watch_network adds the system's network-change notices; timed_wait false times every wait through a timer descriptor, as on a Linux kernel without epoll_pwait2 (Apple's wait is always timed).
    static std::unique_ptr<Poller> open(bool watch_network, bool timed_wait);
    ~Poller();
    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    void add(int fd);
    void set_writable(int fd, bool wanted);
    // Ends the wait under way, or the next one, at once; from any thread.
    void wake();
    // Sleeps up to delay_us, not at all at 0 or less, and returns how many sockets it put in ready.
    int wait(std::int64_t delay_us, SocketReady (&ready)[kMaxReady], LoopWoken& woken);

private:
    Poller() = default;

    int fd_ = -1;
#if defined(__APPLE__)
    void* monitor_ = nullptr; // nw_path_monitor_t
    void* queue_ = nullptr;   // dispatch_queue_t the monitor reports on
#else
    int timer_fd_ = -1;
    int wake_fd_ = -1;
    int netlink_fd_ = -1;
    bool timed_wait_ = true; // False once the kernel turned out to have no epoll_pwait2.
#endif
};

// A thread's CPU clock, noted on that thread and read from any other while it runs.
class ThreadClock {
public:
    void note_this_thread();
    bool known() const { return known_.load(std::memory_order_relaxed); }
    // A later thread may take an ended one's id, and with it its clock.
    void forget() { known_.store(false); }
    bool read_ns(std::uint64_t& ns) const;

private:
#if defined(__APPLE__)
    unsigned int thread_ = 0; // mach_port_t
#else
    clockid_t clock_{};
#endif
    std::atomic<bool> known_{false};
};

// Names the calling network thread as the system's tools show it; on Apple it also takes the user-interactive priority, so a busy machine does not hold it up.
void name_this_thread(const char* name);

// What to change when the system grants smaller socket buffers than asked.
const char* socket_buffer_advice();

} // namespace dv::net::quic
