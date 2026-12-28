#include <doctest/doctest.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "agent/async_process.hpp"
#include "agent/protocol.hpp"
#include "agent_code.hpp"
#include "node_support.hpp"
#include "test_code_process.hpp"
#include "test_support.hpp"

using namespace dv;
using namespace dv::code_process;
using agent_test::Counter;

namespace {

using Clock = std::chrono::steady_clock;
constexpr Author kAgent{kLocalDevice, 7};
// A process starts and answers well within this; the steps go on meanwhile.
constexpr auto kSoon = std::chrono::seconds(20);
// At idle priority 50 pushes took 13 seconds and more beside busy cores, and at the lowest normal one no more than 7.
constexpr auto kNotStarved = std::chrono::seconds(12);
// The sanitizers make every read and write several times slower.
constexpr int kMany = kSanitized ? 3000 : 100000;

struct Board {
    std::string error;
    std::unique_ptr<SharedWorld> shared = SharedWorld::create(0, test_place(), &error);
    std::unique_ptr<World> world = board_world(*shared);
    Id id = world->create();
    std::vector<std::pair<Author, std::string>> told;

    Board() {
        world->set(id, Counter{});
        on_async_news(*world, [this](const std::string& system, Author a, const std::string& what, bool) { told.push_back({a, system + ": " + what}); });
    }
    void add(const std::string& name, const std::string& what) { async_system(*world, name, in_own_process(*shared, DV_TEST_ASYNC_SYSTEM, what), kAgent); }
    uint64_t value() const { return world->get<Counter>(id)->value; }
    bool step_until(const std::function<bool()>& done) {
        for (const auto late = Clock::now() + kSoon; !done(); world->step())
            if (Clock::now() > late) return false;
        return true;
    }
    std::vector<Id> under(Id id) const {
        std::vector<Id> out;
        world->children(id, [&](Id child) { out.push_back(child); });
        return out;
    }
    World::SystemInfo info(const std::string& name) const {
        for (const World::SystemInfo& s : world->systems())
            if (s.name == name) return s;
        return {};
    }
};

// A process that ended and that its parent took note of is gone altogether.
bool runs(pid_t pid) { return kill(pid, 0) == 0; }

// How long the kernel lets a process's first thread run at a time, in ns; 0 from a kernel that doesn't say.
uint64_t slice_of(pid_t pid) {
    struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t nice;
        uint32_t priority;
        uint64_t runtime, deadline, period;
    } now{};
    return syscall(SYS_sched_getattr, pid, &now, sizeof(now), 0) ? 0 : now.runtime;
}

} // namespace

TEST_CASE("agent system: an asynchronous one runs in a process of its own and goes away when it returns") {
    Board b;
    b.add("counter", "counts to 50");
    b.add("maker", "makes and ends");
    CHECK(b.info("counter").asynchronous);
    REQUIRE(b.step_until([&] { return b.value() == 50; }));
    CHECK(b.step_until([&] { return !b.world->has_system("counter") && !b.world->has_system("maker"); }));
    const std::vector<Id> made = b.under(b.id);
    REQUIRE(made.size() == 1);
    CHECK(b.world->get<Counter>(made[0])->value == 7);
    CHECK(b.told.empty());
}

TEST_CASE("agent system: an asynchronous one that is killed in the middle ends alone, and its author is told") {
    Board b;
    b.add("victim", "waits");
    REQUIRE(b.step_until([&] { return b.value() != 0; }));
    const auto victim = pid_t(b.value());
    CHECK(runs(victim));
    b.add("maker", "makes and ends");
    kill(victim, SIGKILL);
    REQUIRE(b.step_until([&] { return !b.told.empty() && !b.world->has_system("maker"); }));
    CHECK(b.told[0].first == kAgent);
    CHECK(b.told[0].second == "victim: killed by signal 9 (Killed)");
    CHECK(b.info("victim").crashed);
    CHECK_FALSE(runs(victim));
    CHECK(b.under(b.id).size() == 1);

    b.add("another", "counts to 50");
    b.world->system("test.reset", [&](World& w) { w.set(b.id, Counter{}); }, once());
    CHECK(b.step_until([&] { return b.value() == 50; }));
}

TEST_CASE("agent system: an asynchronous one can't write to the board, and what it throws reaches its author") {
    Board b;
    b.world->set(b.id, Counter{test_place().address});
    b.add("writer", "writes to the board");
    REQUIRE(b.step_until([&] { return b.told.size() == 1; }));
    CHECK(b.told[0].second.find("writer: killed by signal ") == 0);
    b.add("thrower", "throws");
    REQUIRE(b.step_until([&] { return b.told.size() == 2; }));
    CHECK(b.told[1].second == "thrower: it threw: no such model");
    b.world->step();
    CHECK(b.value() == test_place().address);
}

TEST_CASE("agent system: an asynchronous one whose type the board can't have is told so, and the board's value stays") {
    Board b;
    b.add("typer", "brings another counter");
    REQUIRE(b.step_until([&] { return !b.told.empty(); }));
    b.world->step();
    REQUIRE(b.told.size() == 1);
    CHECK(b.told[0].first == kAgent);
    CHECK(b.told[0].second.find("typer: the board can't have its agent_test::Counter") == 0);
    CHECK(b.value() == 0);
    CHECK_FALSE(b.info("typer").crashed);
}

TEST_CASE("agent system: an asynchronous one that is removed ends, after a grace also one that never asks") {
    Board b;
    b.add("sleeper", "waits");
    REQUIRE(b.step_until([&] { return b.value() != 0; }));
    const auto sleeper = pid_t(b.value());
    b.world->remove_system("sleeper");
    CHECK(b.step_until([&] { return !runs(sleeper); }));

    b.add("stubborn", "never asks");
    REQUIRE(b.step_until([&] { return b.value() != uint64_t(sleeper); }));
    const auto stubborn = pid_t(b.value());
    const auto removed = Clock::now();
    b.world->remove_system("stubborn");
    CHECK(b.step_until([&] { return !runs(stubborn); }));
    CHECK(Clock::now() - removed > std::chrono::seconds(1));
    CHECK(b.told.empty());
}

TEST_CASE("agent system: an asynchronous one gets on while something else keeps every core busy") {
    std::atomic<bool> done{false};
    std::vector<std::thread> busy;
    for (unsigned i = 0; i < std::thread::hardware_concurrency(); ++i)
        busy.emplace_back([&] { while (!done.load(std::memory_order_relaxed)) {} });
    {
        Board b;
        b.add("sleeper", "waits");
        REQUIRE(b.step_until([&] { return b.value() != 0; }));
        CHECK(sched_getscheduler(pid_t(b.value())) == SCHED_OTHER);
    }
    for (const int entities : {1, kMany}) {
        CAPTURE(entities);
        Board b;
        b.world->system("test.fill", [&](World& w) { for (int i = 1; i < entities; ++i) w.set(w.create(b.id), Counter{uint64_t(i)}); }, once());
        b.world->step();
        const auto from = Clock::now();
        b.add("counter", "counts to 50");
        double pulled = 0;
        for (auto next = from; b.value() < 50 && Clock::now() < from + kNotStarved; std::this_thread::sleep_until(next += std::chrono::microseconds(16667))) {
            b.world->step();
            if (!pulled && b.info("counter").last_pull) pulled = std::chrono::duration<double>(Clock::now() - from).count();
        }
        MESSAGE("with ", entities, " entities: its first pull ended after ", pulled, " s, its 50th push after ", std::chrono::duration<double>(Clock::now() - from).count(), " s");
        CHECK(b.value() == 50);
    }
    done = true;
    for (std::thread& t : busy) t.join();
}

TEST_CASE("node: the board's steps and agents' turns have short slices, so they begin on time, and what they start has ordinary ones") {
    const uint64_t ordinary = slice_of(getpid());
    if (!ordinary) {
        MESSAGE("this kernel is older than Linux 6.12, where all threads have the same slices");
        return;
    }
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    node_run::Node node(board, log);
    REQUIRE_MESSAGE(node_run::attached(board), node_run::text_of(log));
    const pid_t steps = node_run::board_process(node.pid);
    CHECK(slice_of(steps) == 100'000);
    CHECK(slice_of(node_run::code_process_pid(board)) == 100'000);
    CHECK(slice_of(node_run::agent_process(steps)) == ordinary);
    CHECK(slice_of(node.pid) == ordinary);
}

TEST_CASE("agent system: an asynchronous one that there is no memory for ends alone, and its author is told") {
    Board b;
    // What a process and its board share is a file in memory, and here no file may have a size.
    rlimit had;
    REQUIRE(getrlimit(RLIMIT_FSIZE, &had) == 0);
    const rlimit none{0, had.rlim_max};
    const auto had_signal = signal(SIGXFSZ, SIG_IGN);
    b.add("unlucky", "counts to 50");
    setrlimit(RLIMIT_FSIZE, &none);
    b.world->step();
    setrlimit(RLIMIT_FSIZE, &had);
    signal(SIGXFSZ, had_signal);
    b.world->step();
    REQUIRE(b.told.size() == 1);
    CHECK(b.told[0].first == kAgent);
    CHECK(b.told[0].second.find("unlucky: no memory to share with it") == 0);
    CHECK(b.info("unlucky").crashed);
    b.add("maker", "makes and ends");
    CHECK(b.step_until([&] { return b.under(b.id).size() == 1; }));
}

TEST_CASE("agent system: agents' code can't replace or slow down an asynchronous one yet, and is told so") {
    agent_board::AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    w.system("train", [](World& copy) { while (wait(copy)) {} }, asynchronous);
    REQUIRE(b.compile(std::string(agent_board::kHeaders) + "dv::code_process::replace_system(\"train\", [](dv::World&) {});\n"
                      "dv::code_process::set_how_often(\"train\", dv::every(100));\n").ok);
    b.step();
    b.step();
    CHECK(b.notices("agents' code can't change system train: it is asynchronous") == 2);
    for (const World::SystemInfo& s : w.systems())
        if (s.name == "train") CHECK((s.asynchronous && s.author == Author{} && s.how_often == HowOften{}));
}

TEST_CASE("agent system: agents' code stops one of DaVinci's asynchronous systems and starts it again, and is told that a turn can't add one yet") {
    std::atomic<int> began{0}, ended{0};
    agent_board::AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const auto run = [&](const std::string& body) {
        return agent_board::compile_as(b, 7, agent_board::kHeaders + ("dv::code_process::once([](dv::World& w) { " + body + " });\n")).output;
    };
    w.system("train", [&](World& copy) {
        ++began;
        while (wait(copy)) {}
        ++ended;
    }, asynchronous);
    REQUIRE(b.step_until([&] { return began == 1; }));
    CHECK(run("w.remove_system(\"train\");") == "");
    CHECK(b.step_until([&] { return ended == 1; }));
    CHECK_FALSE(w.has_system("train"));
    CHECK(w.in_library("train"));
    CHECK(run("w.system(\"train\");") == "");
    CHECK(b.step_until([&] { return began == 2; }));
    CHECK(run("w.enable_system(\"train\", false);") == "");
    CHECK(b.step_until([&] { return ended == 2; }));
    CHECK(run("w.enable_system(\"train\", true);") == "");
    CHECK(b.step_until([&] { return began == 3; }));

    CHECK(run("w.system(\"mine\", [](dv::World&) {}, dv::asynchronous);") == "system mine is not added: a turn can't add an asynchronous one yet\n");
    CHECK_FALSE(w.has_system("mine"));
}

TEST_CASE("agent system: asynchronous ones end with the board") {
    pid_t left = 0;
    {
        Board b;
        b.add("stubborn", "never asks");
        REQUIRE(b.step_until([&] { return b.value() != 0; }));
        left = pid_t(b.value());
        CHECK(runs(left));
    }
    CHECK_FALSE(runs(left));
}

TEST_CASE("agent system: the list agents' code sees says which systems are asynchronous and when they last pulled and pushed") {
    World::Mirrored board, read;
    std::vector<World::SystemInfo>& list = board.systems;
    list.resize(2);
    list[0].name = "dv.derive";
    list[1].name = "train";
    list[1].asynchronous = true;
    list[1].last_pull = 1200;
    list[1].last_push = 1207;
    REQUIRE(decode(encode(board), read));
    CHECK(read.systems == list);
}
