#include "agent/turns.hpp"

#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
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

template <class F> bool spin_until(F&& there, uint32_t spin_ns) {
    if (there()) return true;
    uint64_t until = Turns::clock_ns() + spin_ns;
    do {
        for (uint32_t i = 0; i < kSpinBatch; ++i) {
            cpu_relax();
            if (there()) return true;
        }
    } while (Turns::clock_ns() < until);
    return false;
}

// Sleeps, unless what it waits for is there, until the signal is raised or its waiter woken, or `timeout_ns` (0: never) passes.
template <class F> void sleep_unless(F&& there, TurnSignal& s, uint64_t timeout_ns) {
    s.sleepers.fetch_add(1, std::memory_order_seq_cst);
    const uint32_t now = s.seq.load(std::memory_order_seq_cst);
    if (!there()) futex_wait(&s.seq, now, timeout_ns);
    s.sleepers.fetch_sub(1, std::memory_order_seq_cst);
}

} // namespace

uint64_t Turns::clock_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * kNsPerSecond + uint64_t(t.tv_nsec);
}

Turns::Memory::~Memory() {
    munmap(at, bytes);
    close(fd);
}

Turns::Turns(std::shared_ptr<const Memory> memory, uint32_t thread, size_t capacity, WaitSettings wait)
    : memory_(std::move(memory)), index_(thread), first_(Block::of(memory_->at, 0, capacity)), b_(Block::of(memory_->at, thread, capacity)), capacity_(capacity),
      wait_(wait), number_(b_->answered.load(std::memory_order_acquire)) {}

std::unique_ptr<Turns> Turns::all(const std::shared_ptr<const Memory>& memory, uint32_t threads, size_t capacity, WaitSettings wait) {
    auto first = std::unique_ptr<Turns>(new Turns(memory, 0, capacity, wait));
    for (uint32_t i = 1; i < threads; ++i) first->others_.push_back(std::unique_ptr<Turns>(new Turns(memory, i, capacity, wait)));
    return first;
}

std::unique_ptr<Turns> Turns::create(size_t capacity, WaitSettings wait, std::string* error, uint32_t threads) {
    const size_t total = threads * Block::whole(capacity);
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
    const std::shared_ptr<const Memory> memory(new Memory{static_cast<std::byte*>(p), total, fd});
    for (uint32_t i = 0; i < threads; ++i) {
        auto* b = new (Block::of(memory->at, i, capacity)) Block();
        b->capacity = capacity;
        b->wait = wait;
        b->threads = threads;
    }
    return all(memory, threads, capacity, wait);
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
    if (b->magic != Block::kMagic || b->threads * Block::whole(b->capacity) != size_t(st.st_size)) {
        munmap(p, size_t(st.st_size));
        if (error) *error = "turns: the handed block is not a turn block";
        return nullptr;
    }
    // A call already made before this mapping is the next one to answer.
    return all(std::shared_ptr<const Memory>(new Memory{static_cast<std::byte*>(p), size_t(st.st_size), fd}), b->threads, b->capacity, b->wait);
}

std::span<std::byte> Turns::message() { return {b_->data(), capacity_}; }

void Turns::start(uint32_t kind, size_t bytes, uint64_t until) {
    DV_CHECK(bytes <= capacity_, "turns: a %zu-byte call does not fit %zu bytes", bytes, capacity_);
    b_->kind = kind;
    b_->bytes = bytes;
    number_ = b_->to_code_process.seq.load(std::memory_order_relaxed) + 1;
    until_ = until;
    raise_signal(b_->to_code_process, number_);
}

bool Turns::out() const { return b_->answered.load(std::memory_order_seq_cst) != b_->to_code_process.seq.load(std::memory_order_seq_cst); }

bool Turns::others_out(const Turns& mine) const {
    return (&mine != this && out()) || std::ranges::any_of(others_, [&](const auto& t) { return t.get() != &mine && t->out(); });
}

Waited Turns::call(uint32_t kind, size_t bytes, const std::function<bool()>& alive, uint64_t until) {
    start(kind, bytes, until);
    size_t which = 0;
    return wait(std::array{this}, which, alive);
}

Waited Turns::wait(std::span<Turns* const> out, size_t& which, const std::function<bool()>& alive) {
    const auto find = [&](auto&& what) {
        const auto at = std::ranges::find_if(out, what);
        if (at != out.end()) which = size_t(at - out.begin());
        return at != out.end();
    };
    const auto answered = [&] { return find([](const Turns* t) { return t->b_->answered.load(std::memory_order_seq_cst) == t->number_; }); };
    const WaitSettings& settings = out[0]->wait_;
    for (bool there = spin_until(answered, settings.turn_spin_ns); !there; there = answered()) {
        sleep_unless(answered, out[0]->first_->to_board_process, settings.check_ns);
        if (answered()) break;
        which = 0;
        const bool gone = find([](const Turns* t) { return t->faulted() != Faulted::None; }) || !alive();
        const bool overdue = !gone && find([now = clock_ns()](const Turns* t) { return now >= t->until_; });
        if ((gone || overdue) && !answered()) return gone ? Waited::Gone : Waited::Overdue;
    }
    return out[which]->take_answer();
}

// Read once, then checked: the code process may write these at any time.
Waited Turns::take_answer() {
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
    ++number_;
    const auto called = [&] { return b_->to_code_process.seq.load(std::memory_order_seq_cst) == number_; };
    bool there = spin_until(called, wait_.spin_ns);
    while (!there) {
        sleep_unless(called, b_->to_code_process, 0);
        // Woken by the call, or early for one soon to come.
        there = spin_until(called, wait_.awake_ns);
    }
#if defined(__SANITIZE_THREAD__)
    // Each turn comes after those before it, whichever thread had them; it can't see that, as the order goes through the board process.
    for (uint32_t i = 0; i < first_->threads; ++i) Block::of(memory_->at, i, capacity_)->answered.load(std::memory_order_acquire);
#endif
    return b_->kind;
}

std::span<const std::byte> Turns::request() const { return {b_->data(), std::min<size_t>(b_->bytes, capacity_)}; }

void Turns::reply(uint32_t kind, size_t bytes, bool continues) {
    DV_CHECK(bytes <= capacity_, "turns: a %zu-byte answer does not fit %zu bytes", bytes, capacity_);
    b_->kind = kind;
    b_->bytes = bytes;
    b_->continues = continues;
    b_->answered.store(number_, std::memory_order_seq_cst);
    TurnSignal& board = first_->to_board_process;
    if (!board.sleepers.load(std::memory_order_seq_cst)) return;
    board.seq.fetch_add(1, std::memory_order_seq_cst);
    futex_wake(&board.seq);
}

void Turns::set_running(uint64_t behavior) { b_->running.store(behavior, std::memory_order_release); }

uint64_t Turns::running() const { return b_->running.load(std::memory_order_acquire); }

void Turns::set_begun(uint32_t events) { b_->begun.store(events, std::memory_order_release); }

uint32_t Turns::begun() const { return b_->begun.load(std::memory_order_acquire); }

void Turns::set_loading(uint64_t what) { b_->loading.store(what, std::memory_order_release); }

uint64_t Turns::loading() const { return b_->loading.load(std::memory_order_acquire); }

void Turns::set_faulted(Faulted f) { b_->faulted.store(uint32_t(f), std::memory_order_release); }

Faulted Turns::faulted() const {
    uint32_t f = b_->faulted.load(std::memory_order_acquire);
    return f <= uint32_t(Faulted::Load) ? Faulted(f) : Faulted::Turn;
}

void Turns::set_resident(uint64_t bytes) { b_->resident.store(bytes, std::memory_order_relaxed); }

uint64_t Turns::resident() const { return b_->resident.load(std::memory_order_relaxed); }

} // namespace dv::code_process
