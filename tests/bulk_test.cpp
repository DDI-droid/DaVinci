#include <doctest/doctest.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <ctime>
#include <functional>
#include <limits>
#include <random>
#include <set>
#include <stdexcept>

#include "davinci/bulk.hpp"
#include "test_components.hpp"

using namespace dv;

namespace {

constexpr float kInfinity = std::numeric_limits<float>::infinity();

using Pairs = std::vector<std::pair<int32_t, int32_t>>;

// Round bodies, and boxes that start where they are.
struct Bodies {
    std::vector<float> x, y, r, right, top;
    float cell = 4;

    void add(float at_x, float at_y, float radius = 1, float wide = 2) {
        x.push_back(at_x);
        y.push_back(at_y);
        r.push_back(radius);
        right.push_back(at_x + wide);
        top.push_back(at_y + wide);
    }
    static bulk::F32 column(const std::vector<float>& v) { return {const_cast<float*>(v.data()), v.size()}; }

    template <class... Most> Pairs near_points(Most... most) const {
        std::vector<int32_t> a, b;
        const size_t n = bulk::point_pairs(column(x), column(y), column(r), cell, a, b, most...);
        return together(n, a, b);
    }
    template <class... Most> Pairs in_boxes(Most... most) const {
        std::vector<int32_t> a, b;
        bulk::Grid grid;
        grid.build(column(x), column(y), column(right), column(top), cell, most...);
        const size_t n = grid.pairs(column(x), column(y), column(r), a, b, most...);
        return together(n, a, b);
    }

    Pairs near_points_one_by_one() const {
        Pairs all;
        for (size_t i = 0; i < x.size(); ++i)
            for (size_t j = i + 1; j < x.size(); ++j) {
                const float dx = x[i] - x[j], dy = y[i] - y[j], near = r[i] + r[j];
                if (dx * dx + dy * dy < near * near) all.emplace_back(int32_t(i), int32_t(j));
            }
        return all;
    }
    Pairs in_boxes_one_by_one() const {
        Pairs all;
        for (size_t i = 0; i < x.size(); ++i)
            for (size_t j = 0; j < x.size(); ++j)
                if (x[i] + r[i] >= x[j] && x[i] - r[i] <= right[j] && y[i] + r[i] >= y[j] && y[i] - r[i] <= top[j]) all.emplace_back(int32_t(i), int32_t(j));
        return all;
    }

private:
    // In one order, so that a pair found twice shows.
    static Pairs together(size_t n, const std::vector<int32_t>& a, const std::vector<int32_t>& b) {
        REQUIRE(a.size() == n);
        REQUIRE(b.size() == n);
        Pairs all;
        for (size_t k = 0; k < n; ++k) all.emplace_back(a[k], b[k]);
        std::ranges::sort(all);
        return all;
    }
};

// 10,000 bodies that rest beside and on top of each other, each touching none.
Bodies resting() {
    Bodies all;
    for (int i = 0; i < 10000; ++i) all.add(float(i % 100) * 2.5f, float(i / 100) * 2.5f);
    return all;
}

// The least that `search` may test without being stopped.
size_t tests_of(const std::function<void(bulk::Limits)>& search) {
    size_t enough = size_t(1) << 32, too_few = 0;
    while (enough - too_few > 1) {
        const size_t most = too_few + (enough - too_few) / 2;
        try {
            search({.pairs = 1 << 24, .tests = most});
            enough = most;
        } catch (const std::length_error&) {
            too_few = most;
        }
    }
    return enough;
}

// How many times as long `run` keeps the processor as `other`: the least of nine each, in turn, so that a machine that slows down slows both.
double times_as_long(const std::function<void()>& run, const std::function<void()>& other) {
    const auto seconds_of = [](const std::function<void()>& one) {
        const std::clock_t start = std::clock();
        one();
        return double(std::clock() - start) / CLOCKS_PER_SEC;
    };
    double mine = kInfinity, others = kInfinity;
    for (int i = 0; i < 9; ++i) {
        mine = std::min(mine, seconds_of(run));
        others = std::min(others, seconds_of(other));
    }
    return mine / others;
}

// How much memory `run` needs beyond what the program has, in MB, in a process of its own.
double memory_of(const std::function<void()>& run) {
    const auto most = [] {
        rusage used{};
        getrusage(RUSAGE_SELF, &used);
#ifdef __APPLE__
        return used.ru_maxrss / (1 << 20);
#else
        return used.ru_maxrss / (1 << 10);
#endif
    };
    const pid_t child = fork();
    if (!child) {
        const auto before = most();
        run();
        _exit(int(std::min<long>(most() - before, 255)));
    }
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    return WEXITSTATUS(status);
}

} // namespace

TEST_CASE("bulk: arithmetic over strided component fields") {
    std::vector<t::Pos> p(100);
    std::vector<t::Vel> v(100);
    for (size_t i = 0; i < 100; ++i) {
        p[i] = {float(i), 0};
        v[i] = {1, 2};
    }
    auto px = bulk::field(p.data(), p.size(), &t::Pos::x);
    auto py = bulk::field(p.data(), p.size(), &t::Pos::y);
    bulk::axpy(px, 0.5f, bulk::field(v.data(), v.size(), &t::Vel::x));
    bulk::axpy(py, 0.5f, bulk::field(v.data(), v.size(), &t::Vel::y));
    CHECK(p[10].x == doctest::Approx(10.5));
    CHECK(p[10].y == doctest::Approx(1.0));
    bulk::clamp(px, 0, 50);
    CHECK(p[99].x == 50);
    CHECK(bulk::sum(py) == doctest::Approx(100));
}

TEST_CASE("bulk: gather, scatter-add and selection") {
    std::vector<float> src = {10, 20, 30, 40}, dst(3), acc(4, 0);
    std::vector<int32_t> idx = {3, 0, 3};
    bulk::gather({dst.data(), 3}, {src.data(), 4}, {idx.data(), 3});
    CHECK(dst == std::vector<float>{40, 10, 40});
    bulk::scatter_add({acc.data(), 4}, {idx.data(), 3}, {dst.data(), 3});
    CHECK(acc[3] == 80);
    CHECK(acc[0] == 10);
    std::vector<int32_t> out(4);
    CHECK(bulk::select_idx({out.data(), 4}, {src.data(), 4}, 25) == 2);
}

TEST_CASE("bulk: grid pairs match a brute-force check") {
    std::mt19937 rng(3);
    std::uniform_real_distribution<float> u(0, 100);
    size_t n = 400, m = 200;
    std::vector<float> x(n), y(n), r(n, 1.5f), lx(m), ly(m), hx(m), hy(m);
    for (size_t i = 0; i < n; ++i) {
        x[i] = u(rng);
        y[i] = u(rng);
    }
    for (size_t j = 0; j < m; ++j) {
        lx[j] = u(rng);
        ly[j] = u(rng);
        hx[j] = lx[j] + u(rng) / 20;
        hy[j] = ly[j] + u(rng) / 20;
    }
    bulk::Grid g;
    g.build({lx.data(), m}, {ly.data(), m}, {hx.data(), m}, {hy.data(), m}, 4);
    std::vector<int32_t> a, b;
    g.pairs({x.data(), n}, {y.data(), n}, {r.data(), n}, a, b);
    std::set<std::pair<int32_t, int32_t>> got, want;
    for (size_t k = 0; k < a.size(); ++k) got.insert({a[k], b[k]});
    for (size_t i = 0; i < n; ++i)
        for (size_t j = 0; j < m; ++j)
            if (!(x[i] + r[i] < lx[j] || x[i] - r[i] > hx[j] || y[i] + r[i] < ly[j] || y[i] - r[i] > hy[j])) want.insert({int32_t(i), int32_t(j)});
    CHECK(got == want);
    CHECK(got.size() == a.size());

    std::vector<int32_t> pa, pb;
    bulk::point_pairs({x.data(), n}, {y.data(), n}, {r.data(), n}, 3, pa, pb);
    std::set<std::pair<int32_t, int32_t>> gp, wp;
    for (size_t k = 0; k < pa.size(); ++k) gp.insert({pa[k], pb[k]});
    for (size_t i = 0; i < n; ++i)
        for (size_t j = i + 1; j < n; ++j) {
            float dx = x[i] - x[j], dy = y[i] - y[j];
            if (dx * dx + dy * dy < 9.0f) wp.insert({int32_t(i), int32_t(j)});
        }
    CHECK(gp == wp);
}

TEST_CASE("bulk: a body that is far away costs a search for near pairs nothing") {
    const Bodies near = resting();
    const auto points = [](const Bodies& of) { return [&of](bulk::Limits most) { of.near_points(most); }; };
    const auto boxes = [](const Bodies& of) { return [&of](bulk::Limits most) { of.in_boxes(most); }; };
    const size_t point_tests = tests_of(points(near)), box_tests = tests_of(boxes(near));
    for (const float far : {1e3f, 1e5f, 1e7f, kInfinity}) {
        CAPTURE(far);
        Bodies all = near;
        all.add(far, -far);
        CHECK(all.near_points() == near.near_points());
        CHECK(double(tests_of(points(all))) < 1.1 * double(point_tests));
        CHECK(double(tests_of(boxes(all))) < 1.1 * double(box_tests));
        CHECK(times_as_long([&] { all.near_points(); }, [&] { near.near_points(); }) < 3);
        CHECK(times_as_long([&] { all.in_boxes(); }, [&] { near.in_boxes(); }) < 3);
        CHECK(memory_of([&] { all.near_points(); }) < 16);
        CHECK(memory_of([&] { all.in_boxes(); }) < 16);
    }
}

TEST_CASE("bulk: bodies that lie a round number of cells apart don't get in each other's way") {
    const size_t point_tests = tests_of([near = resting()](bulk::Limits most) { near.near_points(most); });
    const size_t box_tests = tests_of([near = resting()](bulk::Limits most) { near.in_boxes(most); });
    for (const float apart : {4.0f, 64.0f, 1024.0f, 4096.0f, 65536.0f, 131072.0f, 1000.0f, 10000.0f}) {
        CAPTURE(apart);
        Bodies all;
        for (int i = 0; i < 10000; ++i) all.add(float(i % 100) * apart, float(i / 100) * apart);
        CHECK(tests_of([&](bulk::Limits most) { all.near_points(most); }) <= point_tests);
        CHECK(tests_of([&](bulk::Limits most) { all.in_boxes(most); }) <= box_tests);
    }
}

TEST_CASE("bulk: searches find what looking at every pair finds, however the bodies lie") {
    std::mt19937 rng(7);
    const auto random = [&rng](float low, float high) { return std::uniform_real_distribution<float>(low, high)(rng); };
    const std::pair<const char*, std::function<void(Bodies&, int)>> boards[] = {
        {"close together", [&](Bodies& all, int) { all.add(random(0, 60), random(0, 60)); }},
        {"on both sides of nothing", [&](Bodies& all, int) { all.add(random(-300, 300), random(-300, 300), random(0, 6), random(0, 20)); }},
        {"in two heaps far apart", [&](Bodies& all, int i) { all.add((i % 2 ? 1e6f : -1e6f) + random(0, 60), random(0, 60)); }},
        {"in one line", [&](Bodies& all, int i) { all.add(float(i) * 1.9f, 0); }},
        {"in columns that are 1,024 cells apart", [&](Bodies& all, int i) { all.add(float(i % 20) * 4096, float(i / 20) * 1.9f); }},
        {"one of them as large as the board", [&](Bodies& all, int i) { all.add(random(0, 900), random(0, 900), i == 5 ? 2000 : 1, i == 9 ? 3000 : 2); }},
        {"over a floor without an end", [&](Bodies& all, int i) { i ? all.add(random(0, 900), random(0, 60)) : all.add(-1e9f, -1e9f, 1, 4e9f); }},
        {"some of them nowhere", [&](Bodies& all, int i) { all.add(i % 50 ? random(0, 300) : i % 100 ? kInfinity : -kInfinity, random(0, 60)); }},
        {"three of them", [&](Bodies& all, int i) { if (i < 3) all.add(float(i), 0); }},
    };
    for (const auto& board : boards)
        for (const float cell : {0.5f, 4.0f, 50.0f}) {
            CAPTURE(board.first);
            CAPTURE(cell);
            Bodies all;
            all.cell = cell;
            for (int i = 0; i < 600; ++i) board.second(all, i);
            CHECK(all.near_points() == all.near_points_one_by_one());
            CHECK(all.in_boxes() == all.in_boxes_one_by_one());
        }
}
