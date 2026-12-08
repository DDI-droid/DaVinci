#include <doctest/doctest.h>
#include <poll.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>

#include "agent/turns.hpp"

using namespace dv::agent;

namespace {

constexpr size_t kCapacity = size_t(1) << 20;
enum : uint32_t { kAdd = 1, kDie = 2, kSlow = 3, kBig = 4 };
constexpr uint64_t kDyingBehavior = 0xB0B;
constexpr useconds_t kSlowUs = 20000;

// A process that answers turns: adds one to each byte, dies when told, answers slowly when told.
pid_t start_answering(int fd) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    // The test runner's crash handler is the parent's; this process dies plainly.
    signal(SIGABRT, SIG_DFL);
    auto t = Turns::map(fd, nullptr);
    if (!t) _exit(3);
    for (;;) {
        uint32_t kind = t->next();
        std::span<const std::byte> req = t->request();
        std::vector<std::byte> call(req.begin(), req.end());
        if (kind == kDie) {
            t->set_running(kDyingBehavior);
            std::abort();
        }
        if (kind == kSlow) usleep(kSlowUs);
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

} // namespace

TEST_CASE("turns: a step goes to the agent process and back, spinning first") { hand_turns(WaitSettings{}); }

TEST_CASE("turns: a step goes to the agent process and back when both sides sleep at once") { hand_turns(WaitSettings{0, 1000000}); }

TEST_CASE("turns: an answer that takes longer than the spin wakes the sleeping caller") {
    auto t = Turns::create(kCapacity, WaitSettings{1000, 1000000}, nullptr);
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

TEST_CASE("turns: an agent process that dies during a turn never leaves the caller waiting, and names what ran") {
    auto t = Turns::create(kCapacity, WaitSettings{1000, 1000000}, nullptr);
    REQUIRE(t);
    Child c(start_answering(t->fd()));
    REQUIRE(add_one(*t, c, 1) == Waited::Answered);
    CHECK(t->call(kDie, 0, [&] { return c.alive(); }) == Waited::Gone);
    CHECK(t->running() == kDyingBehavior);
    CHECK_FALSE(c.alive());
}
