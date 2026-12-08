#include <doctest/doctest.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <bit>

#include "agent/shared_world.hpp"
#include "test_agent.hpp"

using namespace dv;
using namespace dv::agent;

namespace {

// A smaller reserve than the node's keeps tests light; the address is the node's own.
constexpr size_t kTestReserve = size_t(1) << 32;

WorldPlace test_place() { return WorldPlace{WorldPlace::kDefaultAddress, kTestReserve}; }

} // namespace

TEST_CASE("shared world: the place is checked against this machine's address bits") {
    uintptr_t end = user_address_end();
    REQUIRE(end);
    CHECK(std::has_single_bit(end));
    // 39 bits is the smallest user range Linux runs with on arm64; x86-64 has 47.
    CHECK(end >= uintptr_t(1) << 39);
    CHECK(check_place(test_place()).empty());
    CHECK(check_place(WorldPlace{}).empty());

    WorldPlace past{end - (size_t(1) << 30), size_t(1) << 31};
    std::string why = check_place(past);
    CHECK(why.find("bit user address range") != std::string::npos);

    WorldPlace crooked{WorldPlace::kDefaultAddress + 4096, kTestReserve};
    CHECK(check_place(crooked).find("aligned") != std::string::npos);
    std::string error;
    CHECK_FALSE(SharedWorld::create(0, past, &error));
    CHECK_FALSE(error.empty());
}

TEST_CASE("shared world: another process maps it at the same place and finds the same world") {
    std::string error;
    auto shared = SharedWorld::create(0, test_place(), &error);
    REQUIRE(shared);
    std::unique_ptr<World> board = shared->make_world();
    World& w = *board;
    Id e = w.create();
    w.set(e, agent_test::Counter{41});
    w.step();
    CHECK(reinterpret_cast<uintptr_t>(&shared->arena()) == WorldPlace::kDefaultAddress);

    pid_t pid = fork();
    if (pid == 0) {
        // As the board's agent process does: nothing at the place yet, then the world mapped there.
        munmap(reinterpret_cast<void*>(WorldPlace::kDefaultAddress), kTestReserve);
        auto again = SharedWorld::map(shared->fd(), test_place(), nullptr);
        std::unique_ptr<World> mapped = again ? again->make_world() : nullptr;
        bool ok = mapped && mapped->alive(e) && mapped->get<agent_test::Counter>(e)->value == 41;
        if (ok) mapped->write<agent_test::Counter>(e)->value = 42;
        _exit(ok ? 0 : 3);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(w.get<agent_test::Counter>(e)->value == 42);
    bool marked = false;
    for (const Change& c : w.step_changes()) marked |= c.id == e && c.type == w.type<agent_test::Counter>();
    CHECK(marked);
}
