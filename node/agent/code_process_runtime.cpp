#include "agent/code_process_runtime.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "agent/once.hpp"
#include "agent/wire.hpp"
#include "short_slices.hpp"

namespace dv::code_process {

namespace {

// Which thread this is, for the fault handler, and the turns it writes to; for a thread that agents' code started, the first's.
thread_local Faulted t_role = Faulted::Turn;
thread_local Turns* t_turns = nullptr;
std::atomic<Turns*> g_turns{nullptr};
constexpr int kFaults[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS};
// Room for the handler when the fault is a stack overflow.
constexpr size_t kFaultStack = size_t(64) << 10;
// How often the turn thread measures the process's memory, always after answering.
constexpr uint64_t kMeasureEveryNs = 250000000;

// Records which thread faulted, and lets the other threads end their turns, as what those did counts; the fault then takes its default course when it repeats or abort raises again.
void on_fault(int) {
    Turns* const first = g_turns.load(std::memory_order_relaxed);
    Turns* const mine = t_turns ? t_turns : first;
    mine->set_faulted(t_role);
    while (first->others_out(*mine)) poll(nullptr, 0, 1);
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

} // namespace

void CodeProcessRuntime::as_thread(Faulted role, Turns& turns) {
    t_role = role;
    t_turns = &turns;
    fault_stack();
}

CodeProcessRuntime::CodeProcessRuntime(int argc, char** argv) {
    const ProgramArgs args = parse_program_args(argc, argv);
    std::string error;
    shared_ = SharedWorld::map(kWorldFd, args.place, &error);
    if (!shared_) quit("%s", error.c_str());
    begin_program(args);
    turns_ = Turns::map(kTurnsFd, &error);
    if (!turns_) quit("%s", error.c_str());
    for (uint32_t i = 0; i < turns_->threads(); ++i) {
        TurnThread& t = threads_.emplace_back();
        t.world = i ? std::make_unique<World>(&world().store()) : shared_->make_world();
        t.world->on_error = [](const std::string& why) { OnceQueue::get().print(why + "\n"); };
        t.commands = std::make_unique<TurnCommands>(*t.world);
        t.turns = &turns_->thread(i);
    }
    catch_faults(*turns_);
}

bool CodeProcessRuntime::send(uint32_t kind, std::span<const std::byte> body) {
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

namespace {

// An answer bigger than one message goes in parts, each fetched by the board process with kContinueCall.
void reply(Turns& turns, const Answer& a) {
    size_t at = 0;
    for (;;) {
        size_t n = std::min(a.bytes.size() - at, turns.capacity());
        // An empty answer has no bytes to copy, and memcpy may not be handed its null data.
        if (n) std::memcpy(turns.message().data(), a.bytes.data() + at, n);
        at += n;
        bool continues = at < a.bytes.size();
        turns.reply(a.kind, n, continues);
        if (!continues) return;
        if (turns.next() != kContinueCall) quit("the board process stopped reading an answer in parts");
    }
}

} // namespace

void CodeProcessRuntime::serve() {
    for (size_t i = 1; i < threads_.size(); ++i) std::thread([this, i] { serve(threads_[i]); }).detach();
    serve(threads_[0]);
}

void CodeProcessRuntime::serve(TurnThread& on) {
    as_thread(Faulted::Turn, *on.turns);
    // The step waits for each turn.
    ask_for_short_slices();
    std::vector<std::byte> call;
    uint64_t measured = 0;
    for (;;) {
        uint32_t kind = on.turns->next();
        std::span<const std::byte> req = on.turns->request();
        call.assign(req.begin(), req.end());
        auto it = handlers_.find(kind);
        Answer a = it == handlers_.end() ? Answer{} : it->second(on, call);
        on.world->end_turn();
        on.turns->set_running(0);
        reply(*on.turns, a);
        // Non-dumpable, this process is closed to the board process's reads of /proc; it says how much memory it holds.
        if (uint64_t now = Turns::clock_ns(); now - measured >= kMeasureEveryNs) {
            turns_->set_resident(resident_bytes());
            measured = now;
        }
    }
}

} // namespace dv::code_process
