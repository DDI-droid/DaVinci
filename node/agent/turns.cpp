#include "agent/turns.hpp"

#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>

#include "agent/turns_block.hpp"

namespace dv::code_process {

namespace {

constexpr uint32_t kSpinBatch = 64;
constexpr uint64_t kNsPerSecond = 1000000000ull;

void cpu_relax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

// The block is MAP_SHARED, so the futex is keyed by the page, not the process.
void futex_wait(std::atomic<uint32_t>* word, uint32_t value, uint64_t timeout_ns) {
    timespec t{time_t(timeout_ns / kNsPerSecond), long(timeout_ns % kNsPerSecond)};
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAIT, value, timeout_ns ? &t : nullptr, nullptr, 0);
}

void futex_wake(std::atomic<uint32_t>* word) { syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0); }

void raise_signal(TurnSignal& s, uint32_t value) {
    s.seq.store(value, std::memory_order_seq_cst);
    if (s.sleepers.load(std::memory_order_seq_cst)) futex_wake(&s.seq);
}

bool spin_for(const TurnSignal& s, uint32_t target, uint32_t spin_ns) {
    if (s.seq.load(std::memory_order_acquire) == target) return true;
    uint64_t until = Turns::clock_ns() + spin_ns;
    do {
        for (uint32_t i = 0; i < kSpinBatch; ++i) {
            cpu_relax();
            if (s.seq.load(std::memory_order_acquire) == target) return true;
        }
    } while (Turns::clock_ns() < until);
    return false;
}

// Sleeps, unless the signal is already at target, until it is raised or its waiter woken, or `timeout_ns` (0: never) passes.
void sleep_once(TurnSignal& s, uint32_t target, uint64_t timeout_ns) {
    s.sleepers.fetch_add(1, std::memory_order_seq_cst);
    uint32_t cur = s.seq.load(std::memory_order_seq_cst);
    if (cur != target) futex_wait(&s.seq, cur, timeout_ns);
    s.sleepers.fetch_sub(1, std::memory_order_seq_cst);
}

// Sleeps until the signal reaches target; each `check_ns` asks `carry_on`, and gives up when it says no.
bool sleep_for(TurnSignal& s, uint32_t target, uint64_t check_ns, const std::function<bool()>& carry_on) {
    for (;;) {
        sleep_once(s, target, check_ns);
        if (s.seq.load(std::memory_order_acquire) == target) return true;
        if (!carry_on()) return s.seq.load(std::memory_order_acquire) == target;
    }
}

} // namespace

uint64_t Turns::clock_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * kNsPerSecond + uint64_t(t.tv_nsec);
}

Turns::Turns(Block* b, size_t mapped, int fd, size_t capacity, WaitSettings wait)
    : b_(b), mapped_(mapped), fd_(fd), capacity_(capacity), wait_(wait) {}

Turns::~Turns() {
    munmap(b_, mapped_);
    close(fd_);
}

std::unique_ptr<Turns> Turns::create(size_t capacity, WaitSettings wait, std::string* error) {
    size_t total = Block::header() + capacity;
    int fd = memfd_create("davinci-turns", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, off_t(total)) != 0) {
        if (error) *error = std::string("turns: cannot make shared memory: ") + std::strerror(errno);
        if (fd >= 0) close(fd);
        return nullptr;
    }
    void* p = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
    if (p == MAP_FAILED) {
        if (error) *error = std::string("turns: cannot map shared memory: ") + std::strerror(errno);
        close(fd);
        return nullptr;
    }
    auto* b = new (p) Block();
    b->capacity = capacity;
    b->wait = wait;
    return std::unique_ptr<Turns>(new Turns(b, total, fd, capacity, wait));
}

std::unique_ptr<Turns> Turns::map(int fd, std::string* error) {
    struct stat st;
    if (fstat(fd, &st) != 0 || size_t(st.st_size) < Block::header()) {
        if (error) *error = "turns: the handed block is missing or too small";
        return nullptr;
    }
    void* p = mmap(nullptr, size_t(st.st_size), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
    if (p == MAP_FAILED) {
        if (error) *error = std::string("turns: cannot map the handed block: ") + std::strerror(errno);
        return nullptr;
    }
    auto* b = static_cast<Block*>(p);
    if (b->magic != Block::kMagic || Block::header() + b->capacity != size_t(st.st_size)) {
        munmap(p, size_t(st.st_size));
        if (error) *error = "turns: the handed block is not a turn block";
        return nullptr;
    }
    // A call already made before this mapping is the next one to answer.
    auto t = std::unique_ptr<Turns>(new Turns(b, size_t(st.st_size), fd, b->capacity, b->wait));
    t->seen_ = b->to_board_process.seq.load(std::memory_order_acquire);
    return t;
}

std::span<std::byte> Turns::message() { return {b_->data(), capacity_}; }

Waited Turns::call(uint32_t kind, size_t bytes, const std::function<bool()>& alive, uint64_t until) {
    DV_CHECK(bytes <= capacity_, "turns: a %zu-byte call does not fit %zu bytes", bytes, capacity_);
    b_->kind = kind;
    b_->bytes = bytes;
    uint32_t n = b_->to_code_process.seq.load(std::memory_order_relaxed) + 1;
    raise_signal(b_->to_code_process, n);
    bool answered = spin_for(b_->to_board_process, n, wait_.turn_spin_ns);
    bool gone = false;
    if (!answered) {
        std::function<bool()> carry_on = [&] {
            gone = !alive() || faulted() != Faulted::None;
            return !gone && clock_ns() < until;
        };
        answered = sleep_for(b_->to_board_process, n, wait_.check_ns, carry_on);
    }
    if (!answered) return gone ? Waited::Gone : Waited::Overdue;
    // Read once, then checked: the code process may write these at any time.
    answer_kind_ = b_->kind;
    uint64_t got = b_->bytes;
    uint32_t continues = b_->continues;
    if (got > capacity_ || continues > 1) return Waited::Broken;
    answer_bytes_ = size_t(got);
    answer_continues_ = continues == 1;
    return Waited::Answered;
}

std::span<const std::byte> Turns::answer() const { return {b_->data(), answer_bytes_}; }

void Turns::wake() {
    TurnSignal& s = b_->to_code_process;
    if (wait_.awake_ns && s.sleepers.load(std::memory_order_seq_cst)) futex_wake(&s.seq);
}

uint32_t Turns::next() {
    uint32_t n = seen_ + 1;
    bool called = spin_for(b_->to_code_process, n, wait_.spin_ns);
    while (!called) {
        sleep_once(b_->to_code_process, n, 0);
        // Woken by the call, or early for one soon to come.
        called = spin_for(b_->to_code_process, n, wait_.awake_ns);
    }
    seen_ = n;
    return b_->kind;
}

std::span<const std::byte> Turns::request() const { return {b_->data(), std::min<size_t>(b_->bytes, capacity_)}; }

void Turns::reply(uint32_t kind, size_t bytes, bool continues) {
    DV_CHECK(bytes <= capacity_, "turns: a %zu-byte answer does not fit %zu bytes", bytes, capacity_);
    b_->kind = kind;
    b_->bytes = bytes;
    b_->continues = continues;
    raise_signal(b_->to_board_process, seen_);
}

void Turns::set_running(uint64_t behavior) { b_->running.store(behavior, std::memory_order_release); }

uint64_t Turns::running() const { return b_->running.load(std::memory_order_acquire); }

void Turns::set_begun(uint32_t events) { b_->begun.store(events, std::memory_order_release); }

uint32_t Turns::begun() const { return b_->begun.load(std::memory_order_acquire); }

void Turns::set_compiling(uint64_t what) { b_->compiling.store(what, std::memory_order_release); }

uint64_t Turns::compiling() const { return b_->compiling.load(std::memory_order_acquire); }

void Turns::set_faulted(Faulted f) { b_->faulted.store(uint32_t(f), std::memory_order_release); }

Faulted Turns::faulted() const {
    uint32_t f = b_->faulted.load(std::memory_order_acquire);
    return f <= uint32_t(Faulted::Compile) ? Faulted(f) : Faulted::Turn;
}

void Turns::set_resident(uint64_t bytes) { b_->resident.store(bytes, std::memory_order_relaxed); }

uint64_t Turns::resident() const { return b_->resident.load(std::memory_order_relaxed); }

} // namespace dv::code_process
