#include <doctest/doctest.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <bit>

#include "agent/shared_world.hpp"
#include "test_board_process.hpp"
#include "test_support.hpp"

using namespace dv;
using namespace dv::board_process;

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

    WorldPlace crooked{test_place().address + 4096, kTestReserve};
    CHECK(check_place(crooked).find("aligned") != std::string::npos);
    std::string error;
    CHECK_FALSE(SharedWorld::create(0, past, &error));
    CHECK_FALSE(error.empty());
}

TEST_CASE("shared world: a place something in the process already holds is refused with the reason, never a crash") {
    std::string error;
    auto first = SharedWorld::create(0, test_place(), &error);
    REQUIRE_MESSAGE(first, error);
    CHECK(check_place(test_place()).find("already holds") != std::string::npos);
    auto second = SharedWorld::create(0, test_place(), &error);
    CHECK_FALSE(second);
    CHECK(error.find("already holds") != std::string::npos);
    first.reset();
    CHECK(check_place(test_place()).empty());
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
    CHECK(reinterpret_cast<uintptr_t>(&shared->arena()) == test_place().address);

    pid_t pid = fork();
    if (pid == 0) {
        // As the board process does: nothing at the place yet, then the world mapped there.
        munmap(reinterpret_cast<void*>(test_place().address), kTestReserve);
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
