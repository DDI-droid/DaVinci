// Speed, printed and not checked: run with --no-skip --test-case="speed*".
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdio>

#include "snippets.hpp"
#include "two_processes.hpp"

using namespace test;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kBoard = 100, kRounds = 9;

double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

// Median, least and most of a few rounds.
void print(const char* what, std::vector<double> all) {
    std::sort(all.begin(), all.end());
    std::printf("RESULT %s_ms=%.1f (%.1f to %.1f)\n", what, all[all.size() / 2], all.front(), all.back());
    std::fflush(stdout);
}

void must(const std::string& problem) {
    if (!problem.empty()) FAIL(problem);
}

// One good snippet: until its system first ran, and until the next one can be compiled.
struct Times {
    std::vector<double> first_run, ready;

    void add(TwoProcesses& both, const std::string& source, const std::string& system) {
        const auto from = Clock::now();
        const Compiled c = both.compiler->compile(source);
        must(c.ok ? "" : c.diagnostics);
        must(both.code->start(c.code).what);
        first_run.push_back(ms(both.code->run(system) - from));
        must(both.compiler->started(true));
        ready.push_back(ms(Clock::now() - from));
    }
};

} // namespace

TEST_CASE("speed: a board of 100 snippets" * doctest::skip()) {
    TwoProcesses both;
    for (int i = 0; i < kBoard; ++i) must(both.add(snippets::board(i)));
    const std::vector<Code> board = both.kept;

    int small = 1000, large = 2000;
    Times lines_10, lines_200, after_error, warming;
    const auto add_small = [&](Times& times) {
        const int n = small++;
        times.add(both, snippets::small(n), "drift-" + std::to_string(n));
    };
    const auto add_large = [&](Times& times) {
        const int n = large++;
        times.add(both, snippets::large(n), "boids-steer-" + std::to_string(n));
    };
    for (int i = 0; i < 2; ++i) add_small(warming);
    for (int i = 0; i < kRounds; ++i) add_small(lines_10);
    for (int i = 0; i < 2; ++i) add_large(warming);
    for (int i = 0; i < kRounds; ++i) add_large(lines_200);
    for (int i = 0; i < kRounds; ++i) {
        if (both.compiler->compile(snippets::misspelled(small)).ok) FAIL("the misspelled snippet compiled");
        add_small(after_error);
    }
    print("10_lines source_to_first_run", lines_10.first_run);
    print("10_lines source_to_ready_for_next", lines_10.ready);
    print("200_lines source_to_first_run", lines_200.first_run);
    print("200_lines source_to_ready_for_next", lines_200.ready);
    print("error_then_10_lines error_to_first_run", after_error.first_run);

    std::vector<double> restarts;
    for (int i = 0; i < kRounds; ++i) {
        const auto from = Clock::now();
        CodeProcess fresh;
        for (const Code& c : board) must(fresh.start(c).what);
        restarts.push_back(ms(fresh.run("boids-steer-99") - from));
    }
    print("restart_100_snippets process_start_to_first_run", restarts);
}
