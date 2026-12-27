// Agents' code is compiled once, in the agent process; the code process loads what came of it and runs it.
#include <signal.h>

#include <cstdio>
#include <utility>

#include "agent_board.hpp"
#include "node_support.hpp"

using namespace agent_board;

namespace {

// Compiling is slower beside the sanitizers, and a smaller board shows the same.
constexpr int kBoard = kSanitized ? 15 : 100;
// How long agents' systems may stand still when the code process starts again, whatever the board has.
constexpr auto kBackAtOnce = std::chrono::seconds(kSanitized ? 10 : 2);
// What a process without LLVM needs at most.
constexpr uint64_t kWithoutLlvm = uint64_t(60) << 20;

double ms(std::chrono::nanoseconds time) { return std::chrono::duration<double, std::milli>(time).count(); }

Host& host(AgentBoard& b) { return b.code_process_controller->host(); }

// This process's child that compiles agents' code; 0 while there is none.
pid_t agent_process() {
    for (pid_t child : node_run::children_of(getpid()))
        if (node_run::text_of("/proc/" + std::to_string(child) + "/comm").starts_with("davinci-agent-p")) return child;
    return 0;
}

// The n-th snippet of a board: a system of its own, and a function that uses the one before it.
std::string nth(AgentBoard& b, int n) {
    const std::string number = std::to_string(n), before = n ? "added" + std::to_string(n - 1) + "()" : "0";
    return system_snippet("adds " + number, b.counted, "r->hz += 1;") + "int added" + number + "() { return " + before + " + 1; }\n";
}

// A board with n such snippets, all of them running.
void fill(AgentBoard& b, int n) {
    for (int i = 0; i < n; ++i) host(b).compile(nth(b, i), 0);
    const auto until = std::chrono::steady_clock::now() + kPatience * 3;
    while (b.compiled.size() < size_t(n) && std::chrono::steady_clock::now() < until) b.step();
    REQUIRE(b.compiled.size() == size_t(n));
    for (const CompileResult& r : b.compiled) REQUIRE_MESSAGE(r.ok, r.diagnostics);
}

// Steps until all n systems ran in one step.
void all_run(AgentBoard& b, int n) {
    REQUIRE(b.step_until([&, was = b.count()]() mutable { return b.count() - std::exchange(was, b.count()) == float(n); }));
}

// How many steps in a row all n systems ran in.
int ran_on(AgentBoard& b, int n, int steps) {
    int all = 0;
    for (int i = 0; i < steps; ++i) {
        const float was = b.count();
        b.step();
        all += b.count() - was == float(n);
    }
    return all;
}

} // namespace

TEST_CASE("compiled code: an error costs only its own compile, and the next snippet still sees earlier definitions") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile("int seen_before() { return 5; }\n").ok);
    const pid_t running = host(b).pid();
    const uint64_t bad = host(b).compile("int broken = no_such_name;\n", 0);
    const uint64_t later = host(b).compile("extern \"C\" int dv_uses_seen() { return seen_before(); }\n", 0);
    REQUIRE(b.step_until([&] { return b.compiled.size() == 3; }));
    CHECK(b.compiled[1].id == bad);
    CHECK_FALSE(b.compiled[1].ok);
    CHECK(b.compiled[1].diagnostics.find("no_such_name") != std::string::npos);
    CHECK(b.compiled[2].id == later);
    CHECK_MESSAGE(b.compiled[2].ok, b.compiled[2].diagnostics);
    CHECK(host(b).pid() == running);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: the code process holds neither Clang nor LLVM" * doctest::skip(kSanitized)) {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("runs", b.counted, "r->hz += 1;")).ok);
    all_run(b, 1);
    CHECK(host(b).look().resident < kWithoutLlvm);
}

TEST_CASE("compiled code: a snippet that throws as it starts leaves nothing behind, and its author is told what it threw") {
    AgentBoard b;
    REQUIRE(b.attach());
    const pid_t running = host(b).pid();
    const std::string throws = "#include <stdexcept>\n" + system_snippet("half", b.counted, "r->hz += 1;") +
                               "dv::code_process::on<dv::StepRate>(\"hears half\", [](dv::World&, dv::Id, const dv::StepRate&) {});\n"
                               "int from_half() { return 1; }\nthrow std::runtime_error(\"thrown at start\");\n";
    const CompileResult thrown = b.compile(throws);
    CHECK_FALSE(thrown.ok);
    CHECK_MESSAGE(thrown.diagnostics.find("thrown at start") != std::string::npos, thrown.diagnostics);
    CHECK(host(b).pid() == running);
    CHECK_FALSE(b.world->has_system("half"));
    CHECK(b.code_process_controller->observers().empty());
    CHECK(host(b).session().snippets.empty());
    const CompileResult uses = b.compile("extern \"C\" int dv_uses_half() { return from_half(); }\n");
    CHECK_FALSE(uses.ok);
    CHECK(uses.diagnostics.find("from_half") != std::string::npos);
    REQUIRE(b.compile(system_snippet("whole", b.counted, "r->hz += 1;")).ok);
    all_run(b, 1);
}

TEST_CASE("compiled code: when the agent process dies the systems run on, and the next snippet uses an earlier one's function") {
    AgentBoard b;
    REQUIRE(b.attach());
    fill(b, 2);
    all_run(b, 2);
    const pid_t first = agent_process();
    REQUIRE(first != 0);
    kill(first, SIGKILL);
    CHECK(ran_on(b, 2, 100) == 100);
    REQUIRE(b.step_until([&] { return agent_process() != 0 && agent_process() != first; }));
    const CompileResult next = b.compile(nth(b, 2));
    CHECK_MESSAGE(next.ok, next.diagnostics);
    all_run(b, 3);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: a full board is back at once after a crash, and after an error the next snippet runs without loading anything again") {
    AgentBoard b;
    REQUIRE(b.attach());
    fill(b, kBoard);
    all_run(b, kBoard);

    const auto killed = std::chrono::steady_clock::now();
    kill(host(b).pid(), SIGKILL);
    all_run(b, kBoard);
    const auto stood_still = std::chrono::steady_clock::now() - killed;
    std::printf("RESULT %d snippets: a new code process runs them all %.1f ms after the old one was killed\n", kBoard, ms(stood_still));
    CHECK(stood_still < kBackAtOnce);

    const size_t starts = host(b).starts();
    CHECK_FALSE(b.compile("int broken = no_such_name;\n").ok);
    const auto sent = std::chrono::steady_clock::now();
    REQUIRE(b.compile(nth(b, kBoard)).ok);
    all_run(b, kBoard + 1);
    std::printf("RESULT %d snippets: after an error, the next one runs %.1f ms after it was sent\n", kBoard, ms(std::chrono::steady_clock::now() - sent));
    CHECK(host(b).starts() == starts);
}
