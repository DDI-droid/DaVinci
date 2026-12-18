#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>

#include "platform.hpp"

namespace dv::net::quic {

namespace {

void watch(int epoll_fd, int fd) {
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = fd;
    ::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event);
}

// Tells when the system's addresses, links or routes change, so connections can follow the network instead of waiting to time out.
int open_netlink() {
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return -1;
    sockaddr_nl address{};
    address.nl_family = AF_NETLINK;
    address.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR | RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// Reads the change notices that are waiting; true when there was one.
bool drain_netlink(int fd) {
    bool changed = false;
    alignas(nlmsghdr) char buffer[8192];
    for (;;) {
        const ssize_t size = ::recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
        if (size <= 0) break;
        int remaining = static_cast<int>(size);
        for (const nlmsghdr* message = reinterpret_cast<const nlmsghdr*>(buffer); NLMSG_OK(message, remaining); message = NLMSG_NEXT(message, remaining)) {
            switch (message->nlmsg_type) {
            case RTM_NEWADDR:
            case RTM_DELADDR:
            case RTM_NEWROUTE:
            case RTM_DELROUTE:
            case RTM_NEWLINK:
            case RTM_DELLINK: changed = true; break;
            default: break;
            }
        }
    }
    return changed;
}

// Sleeps up to delay_us in one call where the kernel can time an epoll wait, and through the timer descriptor where it cannot.
int wait_for_events(int epoll_fd, int timer_fd, bool& timed_wait, epoll_event* events, std::int64_t delay_us) {
    if (delay_us <= 0) return ::epoll_wait(epoll_fd, events, Poller::kMaxReady, 0);
#ifdef SYS_epoll_pwait2
    if (timed_wait) {
        timespec timeout{};
        timeout.tv_sec = delay_us / 1000000;
        timeout.tv_nsec = (delay_us % 1000000) * 1000;
        const long count = ::syscall(SYS_epoll_pwait2, epoll_fd, events, Poller::kMaxReady, &timeout, nullptr, 0);
        if (count >= 0 || errno != ENOSYS) return static_cast<int>(count);
    }
#endif
    timed_wait = false;
    itimerspec timer{};
    timer.it_value.tv_sec = delay_us / 1000000;
    timer.it_value.tv_nsec = (delay_us % 1000000) * 1000;
    ::timerfd_settime(timer_fd, 0, &timer, nullptr);
    return ::epoll_wait(epoll_fd, events, Poller::kMaxReady, -1);
}

} // namespace

std::unique_ptr<Poller> Poller::open(bool watch_network, bool timed_wait) {
    std::unique_ptr<Poller> poller(new Poller());
    poller->timed_wait_ = timed_wait;
    poller->fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    poller->timer_fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    poller->wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (poller->fd_ < 0 || poller->timer_fd_ < 0 || poller->wake_fd_ < 0) return nullptr;
    watch(poller->fd_, poller->timer_fd_);
    watch(poller->fd_, poller->wake_fd_);
    if (watch_network) {
        poller->netlink_fd_ = open_netlink();
        if (poller->netlink_fd_ >= 0) watch(poller->fd_, poller->netlink_fd_);
    }
    return poller;
}

Poller::~Poller() {
    for (int fd : {fd_, timer_fd_, wake_fd_, netlink_fd_})
        if (fd >= 0) ::close(fd);
}

void Poller::add(int fd) { watch(fd_, fd); }

void Poller::set_writable(int fd, bool wanted) {
    epoll_event event{};
    event.events = static_cast<std::uint32_t>(EPOLLIN) | (wanted ? static_cast<std::uint32_t>(EPOLLOUT) : 0u);
    event.data.fd = fd;
    ::epoll_ctl(fd_, EPOLL_CTL_MOD, fd, &event);
}

void Poller::wake() {
    const std::uint64_t one = 1;
    const ssize_t ignored = ::write(wake_fd_, &one, sizeof(one));
    (void)ignored;
}

int Poller::wait(std::int64_t delay_us, SocketReady (&ready)[kMaxReady], LoopWoken& woken) {
    epoll_event events[kMaxReady];
    const int count = wait_for_events(fd_, timer_fd_, timed_wait_, events, delay_us);
    int sockets = 0;
    for (int i = 0; i < count; ++i) {
        const int fd = events[i].data.fd;
        if (fd == wake_fd_ || fd == timer_fd_) {
            std::uint64_t drained = 0;
            const ssize_t ignored = ::read(fd, &drained, sizeof(drained));
            (void)ignored;
            if (fd == wake_fd_) woken.woken = true;
            continue;
        }
        if (fd == netlink_fd_) {
            if (drain_netlink(fd)) woken.network = true;
            continue;
        }
        ready[sockets++] = SocketReady{fd, (events[i].events & EPOLLIN) != 0, (events[i].events & EPOLLOUT) != 0, (events[i].events & EPOLLERR) != 0};
    }
    return sockets;
}

void ThreadClock::note_this_thread() {
    if (::pthread_getcpuclockid(::pthread_self(), &clock_) == 0) known_.store(true, std::memory_order_release);
}

bool ThreadClock::read_ns(std::uint64_t& ns) const {
    timespec cpu{};
    if (!known_.load(std::memory_order_acquire) || ::clock_gettime(clock_, &cpu) != 0) return false;
    ns = static_cast<std::uint64_t>(cpu.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(cpu.tv_nsec);
    return true;
}

void name_this_thread(const char* name) { ::pthread_setname_np(::pthread_self(), name); }

const char* socket_buffer_advice() { return "run with CAP_NET_ADMIN, or raise net.core.rmem_max and net.core.wmem_max"; }

} // namespace dv::net::quic
