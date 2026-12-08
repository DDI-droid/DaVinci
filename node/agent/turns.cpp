#include "agent/turns.hpp"

#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>

#include "davinci/base.hpp"

namespace dv::agent {

namespace {

// One direction's signal: a counter the waiter watches, and how many sleep on it.
struct alignas(64) Signal {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint32_t> sleepers{0};
};

constexpr size_t kLine = 64;
constexpr uint32_t kSpinBatch = 64;

void cpu_relax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

uint64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}

// The block is MAP_SHARED, so the futex is keyed by the page, not the process.
void futex_wait(std::atomic<uint32_t>* word, uint32_t value, uint64_t timeout_ns) {
    timespec t{time_t(timeout_ns / 1000000000ull), long(timeout_ns % 1000000000ull)};
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAIT, value, timeout_ns ? &t : nullptr, nullptr, 0);
}

void futex_wake(std::atomic<uint32_t>* word) { syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0); }

void raise_signal(Signal& s, uint32_t value) {
    s.seq.store(value, std::memory_order_seq_cst);
    if (s.sleepers.load(std::memory_order_seq_cst)) futex_wake(&s.seq);
}

bool spin_for(const Signal& s, uint32_t target, uint32_t spin_ns) {
    if (s.seq.load(std::memory_order_acquire) == target) return true;
    uint64_t until = now_ns() + spin_ns;
    do {
        for (uint32_t i = 0; i < kSpinBatch; ++i) {
            cpu_relax();
            if (s.seq.load(std::memory_order_acquire) == target) return true;
        }
    } while (now_ns() < until);
    return false;
}

// Sleeps until the signal reaches target; each `check_ns` (0: never) asks `alive`, and gives up when it says no.
bool sleep_for(Signal& s, uint32_t target, uint64_t check_ns, const std::function<bool()>* alive) {
    for (;;) {
        s.sleepers.fetch_add(1, std::memory_order_seq_cst);
        uint32_t cur = s.seq.load(std::memory_order_seq_cst);
        if (cur != target) futex_wait(&s.seq, cur, check_ns);
        s.sleepers.fetch_sub(1, std::memory_order_seq_cst);
        if (s.seq.load(std::memory_order_acquire) == target) return true;
        if (alive && !(*alive)()) return s.seq.load(std::memory_order_acquire) == target;
    }
}

} // namespace

struct Turns::Block {
    static constexpr uint64_t kMagic = 0x31534E5255545644ull;
    uint64_t magic = kMagic;
    uint64_t capacity = 0;
    WaitSettings wait;
    Signal to_agent, to_main;
    std::atomic<uint64_t> running{0};
    uint32_t kind = 0;
    uint32_t continues = 0;
    uint64_t bytes = 0;

    static size_t header() { return align_up(sizeof(Block), kLine); }
    std::byte* data() { return reinterpret_cast<std::byte*>(this) + header(); }
};

Turns::Turns(Block* b, size_t mapped, int fd) : b_(b), mapped_(mapped), fd_(fd) {}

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
    return std::unique_ptr<Turns>(new Turns(b, total, fd));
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
    auto t = std::unique_ptr<Turns>(new Turns(b, size_t(st.st_size), fd));
    t->seen_ = b->to_main.seq.load(std::memory_order_acquire);
    return t;
}

size_t Turns::capacity() const { return b_->capacity; }

std::span<std::byte> Turns::message() { return {b_->data(), b_->capacity}; }

Waited Turns::call(uint32_t kind, size_t bytes, const std::function<bool()>& alive) {
    DV_CHECK(bytes <= b_->capacity, "turns: a %zu-byte call does not fit %zu bytes", bytes, size_t(b_->capacity));
    b_->kind = kind;
    b_->bytes = bytes;
    uint64_t until = now_ns() + b_->wait.deadline_ns;
    uint32_t n = b_->to_agent.seq.load(std::memory_order_relaxed) + 1;
    raise_signal(b_->to_agent, n);
    if (spin_for(b_->to_main, n, b_->wait.spin_ns)) return Waited::Answered;
    bool gone = false;
    std::function<bool()> carry_on = [&] {
        gone = !alive();
        return !gone && now_ns() < until;
    };
    if (sleep_for(b_->to_main, n, b_->wait.check_ns, &carry_on)) return Waited::Answered;
    return gone ? Waited::Gone : Waited::Overdue;
}

uint32_t Turns::answer_kind() const { return b_->kind; }

std::span<const std::byte> Turns::answer() const { return {b_->data(), size_t(b_->bytes)}; }

bool Turns::answer_continues() const { return b_->continues != 0; }

uint32_t Turns::next() {
    uint32_t n = seen_ + 1;
    if (!spin_for(b_->to_agent, n, b_->wait.spin_ns)) sleep_for(b_->to_agent, n, 0, nullptr);
    seen_ = n;
    return b_->kind;
}

std::span<const std::byte> Turns::request() const { return {b_->data(), size_t(b_->bytes)}; }

void Turns::reply(uint32_t kind, size_t bytes, bool continues) {
    DV_CHECK(bytes <= b_->capacity, "turns: a %zu-byte answer does not fit %zu bytes", bytes, size_t(b_->capacity));
    b_->kind = kind;
    b_->bytes = bytes;
    b_->continues = continues;
    raise_signal(b_->to_main, seen_);
}

void Turns::set_running(uint64_t behavior) { b_->running.store(behavior, std::memory_order_release); }

uint64_t Turns::running() const { return b_->running.load(std::memory_order_acquire); }

} // namespace dv::agent
