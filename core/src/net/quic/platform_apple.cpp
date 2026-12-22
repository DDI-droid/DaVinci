#include <Network/Network.h>
#include <dispatch/dispatch.h>
#include <cstdlib>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/event.h>
#include <unistd.h>

#include "platform.hpp"

namespace dv::net::quic {

namespace {

constexpr uintptr_t kWakeEvent = 1;
constexpr uintptr_t kNetworkEvent = 2;

void trigger(int kq, uintptr_t ident) {
    struct kevent event;
    EV_SET(&event, ident, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    ::kevent(kq, &event, 1, nullptr, 0, nullptr);
}

void change(int kq, int fd, short filter, unsigned short flags) {
    struct kevent event;
    EV_SET(&event, static_cast<uintptr_t>(fd), filter, flags, 0, 0, nullptr);
    ::kevent(kq, &event, 1, nullptr, 0, nullptr);
}

} // namespace

std::unique_ptr<Poller> Poller::open(bool watch_network, bool) {
    std::unique_ptr<Poller> poller(new Poller());
    poller->fd_ = ::kqueue();
    if (poller->fd_ < 0) return nullptr;
    ::fcntl(poller->fd_, F_SETFD, FD_CLOEXEC);
    struct kevent users[2];
    EV_SET(&users[0], kWakeEvent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    EV_SET(&users[1], kNetworkEvent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(poller->fd_, users, 2, nullptr, 0, nullptr) != 0) return nullptr;
    if (watch_network) {
        // Apple's own notice that the paths the system offers changed.
        const int kq = poller->fd_;
        dispatch_queue_t queue = dispatch_queue_create("dv-net-watch", DISPATCH_QUEUE_SERIAL);
        nw_path_monitor_t monitor = nw_path_monitor_create();
        nw_path_monitor_set_queue(monitor, queue);
        __block bool first = true;
        nw_path_monitor_set_update_handler(monitor, ^(nw_path_t) {
            if (first) { // The first update is the path as it is when the monitor starts, not a change.
                first = false;
                return;
            }
            trigger(kq, kNetworkEvent);
        });
        nw_path_monitor_start(monitor);
        poller->monitor_ = monitor;
        poller->queue_ = queue;
    }
    return poller;
}

Poller::~Poller() {
    if (monitor_ != nullptr) {
        auto monitor = static_cast<nw_path_monitor_t>(monitor_);
        dispatch_semaphore_t ended = dispatch_semaphore_create(0);
        nw_path_monitor_set_cancel_handler(monitor, ^{
            dispatch_semaphore_signal(ended);
        });
        nw_path_monitor_cancel(monitor);
        dispatch_semaphore_wait(ended, DISPATCH_TIME_FOREVER); // No update comes after this, so none reaches a closed queue.
        dispatch_release(ended);
        nw_release(monitor);
        dispatch_release(static_cast<dispatch_queue_t>(queue_));
    }
    if (fd_ >= 0) ::close(fd_);
}

void Poller::add(int fd) { change(fd_, fd, EVFILT_READ, EV_ADD); }

void Poller::set_writable(int fd, bool wanted) { change(fd_, fd, EVFILT_WRITE, wanted ? EV_ADD : EV_DELETE); }

void Poller::wake() { trigger(fd_, kWakeEvent); }

int Poller::wait(std::int64_t delay_us, SocketReady (&ready)[kMaxReady], LoopWoken& woken) {
    struct kevent events[kMaxReady];
    timespec timeout{};
    if (delay_us > 0) {
        timeout.tv_sec = static_cast<time_t>(delay_us / 1000000);
        timeout.tv_nsec = static_cast<long>((delay_us % 1000000) * 1000);
    }
    const int count = ::kevent(fd_, nullptr, 0, events, kMaxReady, &timeout);
    int sockets = 0;
    for (int i = 0; i < count; ++i) {
        const struct kevent& event = events[i];
        if (event.filter == EVFILT_USER) {
            if (event.ident == kWakeEvent) woken.woken = true;
            else woken.network = true;
            continue;
        }
        const int fd = static_cast<int>(event.ident);
        int at = 0;
        while (at < sockets && ready[at].fd != fd) ++at; // A socket readable and writable comes back as two events.
        if (at == sockets) ready[sockets++] = SocketReady{fd};
        if (event.filter == EVFILT_READ) ready[at].readable = true;
        else if (event.filter == EVFILT_WRITE) ready[at].writable = true;
    }
    return sockets;
}

void ThreadClock::note_this_thread() {
    thread_ = ::pthread_mach_thread_np(::pthread_self());
    known_.store(true, std::memory_order_release);
}

bool ThreadClock::read_ns(std::uint64_t& ns) const {
    if (!known_.load(std::memory_order_acquire)) return false;
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (::thread_info(thread_, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) return false;
    const std::uint64_t seconds = static_cast<std::uint64_t>(info.user_time.seconds) + static_cast<std::uint64_t>(info.system_time.seconds);
    const std::uint64_t micros = static_cast<std::uint64_t>(info.user_time.microseconds) + static_cast<std::uint64_t>(info.system_time.microseconds);
    ns = seconds * 1000000000ull + micros * 1000ull;
    return true;
}

void name_this_thread(const char* name) {
    ::pthread_setname_np(name);
    if (!std::getenv("DV_PROOF_DEFAULT")) ::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}

const char* socket_buffer_advice() { return "raise kern.ipc.maxsockbuf"; }

} // namespace dv::net::quic
