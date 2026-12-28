#include "python_board.hpp"

#include <atomic>
#include <cstdio>

using namespace dv;
using namespace dv::process;
using namespace dv::process::test;
using namespace chart;

namespace {

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// The same work as columns.py, in C++ on a copy of its own.
void move_balls(World& w) {
    pull(w);
    for (int round = 0; round < 5; ++round) {
        const auto from = Clock::now();
        w.query<Ball, const Speed>().each_chunk([](size_t n, const Id*, Ball* balls, const Speed* speeds) {
            for (size_t i = 0; i < n; ++i) {
                balls[i].x += speeds[i].x * 0.5f;
                balls[i].y += speeds[i].y * 0.5f;
            }
        });
        const double loop = ms_since(from);
        const auto pushing = Clock::now();
        push(w);
        const double pushed = ms_since(pushing);
        const auto pulling = Clock::now();
        pull(w);
        std::printf("C++: 100,000 entities in %.2f ms, push %.1f ms, pull %.1f ms\n", loop, pushed, ms_since(pulling));
    }
}

} // namespace

TEST_CASE("python: a query over 100,000 entities hands out their columns, and the push brings every value to the board") {
    constexpr int kBalls = 100000;
    PythonBoard b;
    std::vector<Id> balls;
    for (int i = 0; i < kBalls; ++i) balls.push_back(b.world.create(b.rig.root, Ball{float(i), 0}, Speed{}));
    b.finish(b.run("columns.py"), "columns.py");
    int wrong = 0;
    for (int i = 0; i < kBalls; ++i) {
        const Ball& ball = *b.world.get<Ball>(balls[size_t(i)]);
        wrong += ball.x != float(i) + 2.5f || ball.y != 5.0f;
    }
    CHECK(wrong == 0);

    std::atomic<bool> done{false};
    b.world.system("test.cpp", [&](World& w) {
        move_balls(w);
        done = true;
    }, asynchronous);
    REQUIRE(b.until([&] { return done.load(); }));
    std::printf("%s", b.said("columns.py").c_str());
}

TEST_CASE("python: what each call costs") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{}, Speed{});
    b.finish(b.run("call_costs.py", {arg(id)}), "call_costs.py");
    std::printf("%s", b.said("call_costs.py").c_str());
}
