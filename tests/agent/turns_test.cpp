#include <doctest/doctest.h>
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "agent/turns.hpp"
#include "agent/turns_block.hpp"

using namespace dv::code_process;

namespace {

constexpr size_t kCapacity = size_t(1) << 20;
enum : uint32_t { kAdd = 1, kDie = 2, kSlow = 3, kBig = 4, kHugeAnswer = 5, kRewriteSettings = 6, kSilent = 7, kFaultAndHang = 8, kBoardProcessSleeps = 9 };
constexpr uint64_t kDyingBehavior = 0xB0B;
constexpr useconds_t kSlowUs = 20000;
constexpr uint32_t kRogueSpinNs = 4000000000u;
constexpr auto kShortDeadline = std::chrono::milliseconds(300);
// A wait awake long enough for a test to look in on, and how long a test waits to see something happen.
constexpr uint32_t kLongAwakeNs = 1000000000u;
constexpr auto kSoon = std::chrono::seconds(20);

// The whole block as a rogue code process sees it: every field writable.
Turns::Block* raw_block(int fd) {
    struct stat st;
    fstat(fd, &st);
    return static_cast<Turns::Block*>(mmap(nullptr, size_t(st.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
}

// Answers the call it saw without going through Turns: whatever header a rogue code process writes.
void answer_raw(Turns::Block* b, uint32_t seen, uint64_t bytes) {
    b->bytes = bytes;
    b->continues = 0;
    b->answered.store(seen, std::memory_order_seq_cst);
    b->to_board_process.seq.fetch_add(1, std::memory_order_seq_cst);
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(&b->to_board_process.seq), FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

// A process that answers turns: adds one to each byte, dies, stalls or misbehaves when told.
pid_t start_answering(int fd) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    // Dies plainly and at once: no test runner crash handler, no core dump.
    signal(SIGABRT, SIG_DFL);
    prctl(PR_SET_DUMPABLE, 0);
    auto t = Turns::map(fd, nullptr);
    Turns::Block* raw = raw_block(fd);
    if (!t || raw == MAP_FAILED) _exit(3);
    for (uint32_t seen = 1;; ++seen) {
        uint32_t kind = t->next();
        std::span<const std::byte> req = t->request();
        std::vector<std::byte> call(req.begin(), req.end());
        switch (kind) {
        case kDie:
            t->set_running(kDyingBehavior);
            std::abort();
        case kHugeAnswer:
            answer_raw(raw, seen, uint64_t(kCapacity) * 8);
            continue;
        case kRewriteSettings:
            raw->capacity = uint64_t(1) << 40;
            raw->wait.spin_ns = kRogueSpinNs;
            raw->wait.turn_spin_ns = kRogueSpinNs;
            raw->wait.deadline_ns = UINT64_MAX;
            usleep(kSlowUs);
            break;
        case kSilent: pause(); break;
        case kFaultAndHang:
            t->set_faulted(Faulted::Turn);
            pause();
            break;
        case kBoardProcessSleeps:
            usleep(kSlowUs);
            t->message()[0] = std::byte(raw->to_board_process.sleepers.load());
            t->reply(kind, 1);
            continue;
        case kSlow: usleep(kSlowUs); break;
        default: break;
        }
        size_t n = kind == kBig ? t->capacity() : call.size();
        for (size_t i = 0; i < n; ++i) t->message()[i] = kind == kBig ? std::byte(i) : std::byte(uint8_t(call[i]) + 1);
        t->reply(kind, n);
    }
}

struct Child {
    pid_t pid;
    int pidfd;
    explicit Child(pid_t p) : pid(p), pidfd(int(syscall(SYS_pidfd_open, p, 0))) {}
    ~Child() {
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        close(pidfd);
    }
    bool alive() const {
        pollfd p{pidfd, POLLIN, 0};
        return poll(&p, 1, 0) == 0;
    }
};

Waited add_one(Turns& t, Child& c, uint8_t value) {
    t.message()[0] = std::byte(value);
    return t.call(kAdd, 1, [&] { return c.alive(); });
}

void hand_turns(WaitSettings wait) {
    auto t = Turns::create(kCapacity, wait, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    for (int i = 0; i < 1000; ++i) {
        REQUIRE(add_one(*t, c, uint8_t(i)) == Waited::Answered);
        REQUIRE(t->answer_kind() == kAdd);
        REQUIRE(t->answer().size() == 1);
        REQUIRE(t->answer()[0] == std::byte(uint8_t(i + 1)));
    }
}

WaitSettings short_deadline() {
    WaitSettings w;
    w.deadline_ns = uint64_t(std::chrono::nanoseconds(kShortDeadline).count());
    return w;
}

template <class F> bool soon(F&& happened) {
    auto until = std::chrono::steady_clock::now() + kSoon;
    while (!happened()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace

TEST_CASE("turns: a step goes to the code process and back, spinning first") { hand_turns(WaitSettings{}); }

TEST_CASE("turns: a step goes to the code process and back when both sides sleep at once") { hand_turns(WaitSettings{.spin_ns = 0, .turn_spin_ns = 0}); }

TEST_CASE("turns: an answer that takes longer than the spin wakes the sleeping caller") {
    auto t = Turns::create(kCapacity, WaitSettings{.spin_ns = 1000, .turn_spin_ns = 1000}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    t->message()[0] = std::byte(7);
    CHECK(t->call(kSlow, 1, [&] { return c.alive(); }) == Waited::Answered);
    CHECK(t->answer()[0] == std::byte(8));
}

TEST_CASE("turns: a message fills the whole capacity both ways") {
    auto t = Turns::create(kCapacity, WaitSettings{}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    REQUIRE(t->call(kBig, 0, [&] { return c.alive(); }) == Waited::Answered);
    REQUIRE(t->answer().size() == kCapacity);
    CHECK(t->answer()[kCapacity - 1] == std::byte(uint8_t(kCapacity - 1)));
}

TEST_CASE("turns: a code process that dies during a turn never leaves the caller waiting, and names what ran") {
    auto t = Turns::create(kCapacity, WaitSettings{.spin_ns = 1000, .turn_spin_ns = 1000}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    REQUIRE(add_one(*t, c, 1) == Waited::Answered);
    CHECK(t->call(kDie, 0, [&] { return c.alive(); }) == Waited::Gone);
    CHECK(t->running() == kDyingBehavior);
    CHECK_FALSE(c.alive());
}

TEST_CASE("turns: a code process that dies, faults or hangs while the caller is still spinning is noticed as when it sleeps") {
    WaitSettings w = short_deadline();
    w.turn_spin_ns = 50000000;
    for (uint32_t kind : {kDie, kFaultAndHang, kSilent}) {
        auto t = Turns::create(kCapacity, w, nullptr);
        REQUIRE(t);
        Child c(start_answering(t->fd()));
        REQUIRE(add_one(*t, c, 1) == Waited::Answered);
        auto before = std::chrono::steady_clock::now();
        CHECK(t->call(kind, 0, [&] { return c.alive(); }) == (kind == kSilent ? Waited::Overdue : Waited::Gone));
        CHECK(std::chrono::steady_clock::now() - before < kShortDeadline * 10);
        CHECK(t->running() == (kind == kDie ? kDyingBehavior : 0));
    }
}

TEST_CASE("turns: the caller stays awake while a turn is out, for its own wait; the code process soon sleeps after a turn") {
    auto t = Turns::create(kCapacity, WaitSettings{.turn_spin_ns = kLongAwakeNs}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    REQUIRE(t->call(kBoardProcessSleeps, 0, [&] { return c.alive(); }) == Waited::Answered);
    CHECK(t->answer()[0] == std::byte(0));
    auto before = std::chrono::steady_clock::now();
    const TurnSignal& calls = raw_block(t->fd())->to_code_process;
    CHECK(soon([&] { return calls.sleepers.load() == 1; }));
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::nanoseconds(kLongAwakeNs));
}

TEST_CASE("turns: a code process woken early waits awake, sleeps again when no turn comes, and answers the next one") {
    auto t = Turns::create(kCapacity, WaitSettings{.awake_ns = kLongAwakeNs}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    REQUIRE(add_one(*t, c, 1) == Waited::Answered);
    const TurnSignal& calls = raw_block(t->fd())->to_code_process;
    auto asleep = [&] { return calls.sleepers.load() == 1; };
    REQUIRE(soon(asleep));
    // Asked again until it wakes: it counts itself asleep a moment before it is.
    CHECK(soon([&] {
        t->wake();
        return !asleep();
    }));
    CHECK(soon(asleep));
    REQUIRE(add_one(*t, c, 2) == Waited::Answered);
    CHECK(t->answer()[0] == std::byte(3));
    // And one that comes while it still waits awake.
    REQUIRE(soon(asleep));
    t->wake();
    REQUIRE(add_one(*t, c, 3) == Waited::Answered);
    CHECK(t->answer()[0] == std::byte(4));
}

TEST_CASE("turns: an answer bigger than the block is refused, never read") {
    auto t = Turns::create(kCapacity, WaitSettings{}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    REQUIRE(add_one(*t, c, 1) == Waited::Answered);
    CHECK(t->call(kHugeAnswer, 0, [&] { return c.alive(); }) == Waited::Broken);
}

TEST_CASE("turns: settings the code process overwrites in shared memory change nothing in the board process") {
    auto t = Turns::create(kCapacity, short_deadline(), nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    t->message()[0] = std::byte(1);
    auto before = std::chrono::steady_clock::now();
    REQUIRE(t->call(kRewriteSettings, 1, [&] { return c.alive(); }) == Waited::Answered);
    CHECK(t->capacity() == kCapacity);
    CHECK(t->message().size() == kCapacity);
    REQUIRE(add_one(*t, c, 2) == Waited::Answered);
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(2));
    // A turn with no answer shows the wait itself: the board process's own spin and deadline, not the rogue ones.
    static_assert(std::chrono::nanoseconds(kRogueSpinNs) > kShortDeadline * 10);
    before = std::chrono::steady_clock::now();
    CHECK(t->call(kSilent, 0, [&] { return c.alive(); }) == Waited::Overdue);
    CHECK(std::chrono::steady_clock::now() - before < kShortDeadline * 10);
}

TEST_CASE("turns: each thread answers its own turn, and the board process hears of whichever is done first") {
    WaitSettings wait;
    SUBCASE("awake") {}
    SUBCASE("asleep at once") { wait = {.spin_ns = 0, .turn_spin_ns = 0}; }
    constexpr uint32_t kThreads = 3;
    const auto board = Turns::create(kCapacity, wait, nullptr, kThreads);
    REQUIRE(board);
    REQUIRE(board->threads() == kThreads);
    const auto code = Turns::map(board->fd(), nullptr);
    REQUIRE(code);
    REQUIRE(code->threads() == kThreads);
    // A thread answers with what it was sent, plus one, once the last thread whose turn is to end before its own has answered.
    std::atomic<uint32_t> answered{0};
    std::vector<std::thread> threads;
    for (uint32_t i = 0; i < kThreads; ++i)
        threads.emplace_back([&, i] {
            for (Turns& t = code->thread(i); t.next() != kDie;) {
                const std::byte place = t.request()[0];
                while (answered % kThreads != uint32_t(place)) std::this_thread::yield();
                t.message()[0] = std::byte(uint8_t(place) + 1);
                t.reply(kAdd, 1);
            }
            code->thread(i).reply(kDie, 0);
        });
    const auto alive = [] { return true; };
    for (uint32_t round = 0; round < 300; ++round) {
        std::vector<Turns*> out;
        for (uint32_t i = 0; i < kThreads; ++i) {
            Turns& t = board->thread(i);
            t.message()[0] = std::byte((i + round) % kThreads);
            t.start(kAdd, 1, Turns::clock_ns() + uint64_t(10'000'000'000));
            out.push_back(&t);
        }
        for (uint32_t place = 0; place < kThreads; ++place) {
            size_t which = 0;
            REQUIRE(Turns::wait(out, which, alive) == Waited::Answered);
            REQUIRE((out[which]->index() + round) % kThreads == place);
            REQUIRE(out[which]->answer()[0] == std::byte(place + 1));
            out.erase(out.begin() + ptrdiff_t(which));
            ++answered;
        }
    }
    for (uint32_t i = 0; i < kThreads; ++i) CHECK(board->thread(i).call(kDie, 0, alive) == Waited::Answered);
    for (std::thread& t : threads) t.join();
}

TEST_CASE("turns: a fault the code process records ends the wait at once, even while it is still alive") {
    auto t = Turns::create(kCapacity, WaitSettings{}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    auto before = std::chrono::steady_clock::now();
    CHECK(t->call(kFaultAndHang, 0, [&] { return c.alive(); }) == Waited::Gone);
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::milliseconds(500));
    CHECK(c.alive());
    CHECK(t->faulted() == Faulted::Turn);
}
