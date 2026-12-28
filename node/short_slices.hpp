#pragma once
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdint>

namespace dv {

// For the thread that calls it, slices of 0.1 ms: since Linux 6.12 a thread with shorter ones is served sooner when it wakes. Older kernels take no notice.
inline void ask_for_short_slices() {
    // What sched_setattr takes; the C library has it only since glibc 2.41.
    struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t priority;
        uint64_t runtime, deadline, period;
    } asked{};
    // What this thread starts has ordinary slices again.
    constexpr uint64_t kResetOnFork = 1;
    asked.size = sizeof(asked);
    asked.flags = kResetOnFork;
    asked.nice = getpriority(PRIO_PROCESS, 0);
    asked.runtime = 100'000;
    syscall(SYS_sched_setattr, 0, &asked, 0);
}

} // namespace dv
