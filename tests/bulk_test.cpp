#include <doctest/doctest.h>

#include <algorithm>
#include <random>
#include <set>

#include "davinci/bulk.hpp"
#include "test_components.hpp"

using namespace dv;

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
