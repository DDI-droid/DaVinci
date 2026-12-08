#include <doctest/doctest.h>
#include <signal.h>

#include <chrono>
#include <thread>

#include "agent/host.hpp"
#include "agent/protocol.hpp"
#include "davinci/bytes.hpp"
#include "test_agent.hpp"

using namespace dv;
using namespace dv::agent;

namespace {

constexpr size_t kTestReserve = size_t(1) << 32;
// Loading Clang takes a while on a busy runner; a test fails only past this.
constexpr auto kPatience = std::chrono::seconds(120);
constexpr uint64_t kCrashingBehavior = 77;

HostSettings test_settings() {
    HostSettings s;
    s.program = DV_TEST_AGENT;
    s.engine = DV_CLANG_ENGINE;
    s.turn_bytes = size_t(1) << 20;
    return s;
}

// A board with one element carrying a counter, and its agent process.
struct Board {
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<Host> host;
    Id element;
    std::vector<Crash> crashes;
    std::vector<Frame> frames;

    explicit Board(HostSettings s = test_settings()) {
        shared = SharedWorld::create(0, WorldPlace{WorldPlace::kDefaultAddress, kTestReserve}, nullptr);
        REQUIRE(shared);
        World& w = shared->world();
        element = w.create();
        w.set(element, agent_test::Counter{1});
        w.step();
        host = std::make_unique<Host>(*shared, std::move(s));
        host->on_crash = [this](const Crash& c) { crashes.push_back(c); };
        host->on_message = [this](const Frame& f) { frames.push_back(f); };
    }
    World& world() { return shared->world(); }

    // Steps the board until `done`, as the main process does; false past the patience.
    template <class F> bool step_until(F&& done) {
        auto until = std::chrono::steady_clock::now() + kPatience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > until) return false;
            host->poll();
            world().step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }
    bool attach() {
        return step_until([&] { return host->attached(); });
    }

    Waited call(uint32_t kind, const Writer& body) {
        std::memcpy(host->message().data(), body.buf().data(), body.size());
        return host->call(kind, body.size());
    }
    Waited write(uint64_t value) {
        Writer b;
        b.id(element);
        b.u64(value);
        return call(agent_test::kWrite, b);
    }
    std::vector<Frame> of(Msg kind) const {
        std::vector<Frame> out;
        for (const Frame& f : frames)
            if (f.kind == uint32_t(kind)) out.push_back(f);
        return out;
    }
};

std::string extern_c(const char* name, int value) { return "extern \"C\" int " + std::string(name) + "() { return " + std::to_string(value) + "; }\n"; }

} // namespace

TEST_CASE("agent process: the board runs while it loads, and turns start once it attaches") {
    Board b;
    b.host->start();
    CHECK(b.host->state() == AgentState::Starting);
    for (int i = 0; i < 3; ++i) b.world().step();
    REQUIRE(b.attach());
    CHECK(b.host->starts() == 1);

    Writer hello;
    hello.u32(0xC0FFEE);
    REQUIRE(b.call(agent_test::kEcho, hello) == Waited::Answered);
    CHECK(b.host->answer_kind() == agent_test::kEcho);
    REQUIRE(b.host->answer().size() == 4);
    CHECK(std::memcmp(b.host->answer().data(), hello.buf().data(), 4) == 0);
}

TEST_CASE("agent process: what it writes during a turn is in the board's world, marked changed") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.write(99) == Waited::Answered);
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 99);
    bool marked = false;
    for (const Change& c : b.world().step_changes()) marked |= c.id == b.element && c.type == b.world().type<agent_test::Counter>();
    CHECK(marked);
}

TEST_CASE("agent process: a crash during a turn returns at once, names the behavior, and the agent comes back") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.write(5) == Waited::Answered);

    Writer which;
    which.u64(kCrashingBehavior);
    CHECK(b.call(agent_test::kCrash, which) == Waited::Gone);
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].in_turn);
    CHECK(b.crashes[0].running == kCrashingBehavior);
    CHECK(b.crashes[0].what.find("signal") != std::string::npos);
    CHECK_FALSE(b.host->attached());

    // The board is intact and keeps stepping; the first restart is at once.
    b.world().step();
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 5);
    REQUIRE(b.attach());
    CHECK(b.host->starts() == 2);
    REQUIRE(b.write(6) == Waited::Answered);
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 6);
}

TEST_CASE("agent process: a crash between turns is noticed by the step's poll") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return !b.crashes.empty(); }));
    CHECK_FALSE(b.crashes[0].in_turn);
    CHECK(b.crashes[0].running == 0);
    REQUIRE(b.attach());
    CHECK(b.host->starts() == 2);
}

TEST_CASE("agent process: crashes in a row back off before the next start") {
    HostSettings s = test_settings();
    s.restart.again = std::chrono::milliseconds(400);
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.host->starts() == 2; }));
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.crashes.size() == 2; }));
    auto crashed = std::chrono::steady_clock::now();
    REQUIRE(b.step_until([&] { return b.host->starts() == 3; }));
    CHECK(std::chrono::steady_clock::now() - crashed >= s.restart.again);
    REQUIRE(b.attach());
}

TEST_CASE("agent process: the session's snippets are compiled before it attaches, every time it starts") {
    Board b;
    b.host->session = [] { return std::vector<std::string>{extern_c("dv_loaded_one", 1), extern_c("dv_loaded_two", 2)}; };
    b.host->start();
    REQUIRE(b.attach());
    auto ready = b.of(Msg::Ready);
    REQUIRE(ready.size() == 1);
    LoadResult loaded;
    REQUIRE(decode(ready[0].body, loaded));
    CHECK(loaded.loaded == 2);
    CHECK(loaded.failed == 0);

    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.of(Msg::Ready).size() == 2; }));
    REQUIRE(decode(b.of(Msg::Ready)[1].body, loaded));
    CHECK(loaded.loaded == 2);
}

TEST_CASE("agent process: a snippet with an error reports Clang's message and the session goes on") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    b.host->send(uint32_t(Msg::Compile), encode(CompileRequest{1, 0, "int broken = no_such_name;\n"}));
    b.host->send(uint32_t(Msg::Compile), encode(CompileRequest{2, 0, extern_c("dv_after_error", 3)}));
    REQUIRE(b.step_until([&] { return b.of(Msg::Compiled).size() == 2; }));
    CompileResult first, second;
    REQUIRE(decode(b.of(Msg::Compiled)[0].body, first));
    REQUIRE(decode(b.of(Msg::Compiled)[1].body, second));
    CHECK(first.id == 1);
    CHECK_FALSE(first.ok);
    CHECK(first.diagnostics.find("no_such_name") != std::string::npos);
    CHECK(second.id == 2);
    CHECK(second.ok);
}
