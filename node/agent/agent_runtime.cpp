#include "agent/agent_runtime.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "agent/wire.hpp"

namespace dv::agent {

namespace {

// Which thread this is, for the fault handler; and the block it writes to.
thread_local Faulted t_role = Faulted::None;
std::atomic<Turns*> g_turns{nullptr};
constexpr int kFaults[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS};
// Room for the handler when the fault is a stack overflow.
constexpr size_t kFaultStack = size_t(64) << 10;
// How often the turn thread measures the process's memory, always after answering.
constexpr uint64_t kMeasureEveryNs = 250000000;

// Records which thread faulted; the fault then takes its default course when it repeats or abort raises again.
void on_fault(int) {
    if (Turns* t = g_turns.load(std::memory_order_relaxed)) t->set_faulted(t_role == Faulted::None ? Faulted::Turn : t_role);
}

void fault_stack() {
    stack_t st{};
    st.ss_sp = mmap(nullptr, kFaultStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    st.ss_size = kFaultStack;
    if (st.ss_sp != MAP_FAILED) sigaltstack(&st, nullptr);
}

void catch_faults(Turns& t) {
    g_turns.store(&t, std::memory_order_relaxed);
    struct sigaction sa{};
    sa.sa_handler = on_fault;
    sa.sa_flags = SA_RESETHAND | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : kFaults) sigaction(sig, &sa, nullptr);
}

// The process goes when the main process does, whichever of its threads started this one (PR_SET_PDEATHSIG follows
// that thread). The descriptor is taken before the parent is checked, so it can only be the real parent's.
void watch_parent(pid_t parent) {
    int fd = int(syscall(SYS_pidfd_open, parent, 0));
    if (fd < 0 || getppid() != parent) quit("the main process is gone");
    std::thread([fd] {
        pollfd p{fd, POLLIN, 0};
        while (::poll(&p, 1, -1) < 0 && errno == EINTR) {
        }
        quit("the main process is gone");
    }).detach();
}

} // namespace

void AgentRuntime::as_thread(Faulted role) {
    t_role = role;
    fault_stack();
}

void quit(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fputs("davinci-agent: ", stderr);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    std::_Exit(1);
}

AgentRuntime::AgentRuntime(int argc, char** argv) : args_(parse_agent_args(argc, argv)) {
    if (!args_.error.empty()) quit("%s", args_.error.c_str());
    std::string error;
    shared_ = SharedWorld::map(kWorldFd, args_.place, &error);
    if (!shared_) quit("%s", error.c_str());
    world_ = shared_->make_world();
    commands_ = std::make_unique<TurnCommands>(*world_);
    watch_parent(args_.parent);
    // A crash in agent code is an expected event; a core dump of a process holding Clang delays its restart by seconds.
    if (!args_.core_dumps) prctl(PR_SET_DUMPABLE, 0);
    // Set before Clang loads, so a compile that runs away with memory fails here, not in the node.
    if (args_.memory_limit) {
        rlimit lim{rlim_t(args_.memory_limit), rlim_t(args_.memory_limit)};
        if (setrlimit(RLIMIT_DATA, &lim) != 0) quit("cannot limit memory to %llu bytes", (unsigned long long)args_.memory_limit);
    }
    turns_ = Turns::map(kTurnsFd, &error);
    if (!turns_) quit("%s", error.c_str());
    catch_faults(*turns_);
    as_thread(Faulted::Turn);
}

bool AgentRuntime::send(uint32_t kind, std::span<const std::byte> body) {
    std::lock_guard lock(send_mu_);
    return send_frame(kControlFd, kind, body);
}

uint64_t resident_bytes() {
    std::FILE* f = std::fopen("/proc/self/statm", "re");
    if (!f) return 0;
    unsigned long long size = 0, resident = 0;
    int got = std::fscanf(f, "%llu %llu", &size, &resident);
    std::fclose(f);
    return got == 2 ? uint64_t(resident) * uint64_t(sysconf(_SC_PAGESIZE)) : 0;
}

void AgentRuntime::serve() {
    std::vector<std::byte> call;
    uint64_t measured = 0;
    for (;;) {
        uint32_t kind = turns_->next();
        std::span<const std::byte> req = turns_->request();
        call.assign(req.begin(), req.end());
        auto it = handlers_.find(kind);
        Answer a = it == handlers_.end() ? Answer{} : it->second(call);
        turns_->set_running(0);
        reply(a);
        // Non-dumpable, this process is closed to the main process's reads of /proc; it says how much memory it holds.
        if (uint64_t now = Turns::clock_ns(); now - measured >= kMeasureEveryNs) {
            turns_->set_resident(resident_bytes());
            measured = now;
        }
    }
}

// An answer bigger than one message goes in parts, each fetched by the main process with kContinueCall.
void AgentRuntime::reply(const Answer& a) {
    size_t at = 0;
    for (;;) {
        size_t n = std::min(a.bytes.size() - at, turns_->capacity());
        // An empty answer has no bytes to copy, and memcpy may not be handed its null data.
        if (n) std::memcpy(turns_->message().data(), a.bytes.data() + at, n);
        at += n;
        bool continues = at < a.bytes.size();
        turns_->reply(a.kind, n, continues);
        if (!continues) return;
        if (turns_->next() != kContinueCall) quit("the main process stopped reading an answer in parts");
    }
}

} // namespace dv::agent
