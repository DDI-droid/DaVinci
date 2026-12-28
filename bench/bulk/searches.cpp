// How long a search for near pairs takes: bodies close together and far apart, and one of them far from all others.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

#include "davinci/bulk.hpp"

using namespace dv::bulk;

namespace {

// The median, in microseconds.
template <class F> double us(F&& run) {
    std::vector<double> took(101);
    for (double& t : took) {
        const auto start = std::chrono::steady_clock::now();
        run();
        t = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
    }
    std::ranges::nth_element(took, took.begin() + 50);
    return took[50];
}

void measure(size_t bodies, float wide, float far) {
    std::mt19937 rng(1);
    std::uniform_real_distribution<float> anywhere(0, wide);
    std::vector<float> x(bodies), y(bodies), radius(bodies, 1), right(bodies), top(bodies);
    for (size_t i = 0; i < bodies; ++i) {
        x[i] = anywhere(rng);
        y[i] = i || !far ? anywhere(rng) : far;
        right[i] = x[i] + 3;
        top[i] = y[i] + 3;
    }
    const auto column = [](std::vector<float>& v) { return F32{v.data(), v.size()}; };
    std::vector<int32_t> a, b;
    const double points = us([&] {
        a.clear();
        b.clear();
        point_pairs(column(x), column(y), column(radius), 4, a, b);
    });
    const size_t near = a.size();
    Grid grid;
    const double build = us([&] { grid.build(column(x), column(y), column(right), column(top), 4); });
    const double boxes = us([&] {
        a.clear();
        b.clear();
        grid.pairs(column(x), column(y), column(radius), a, b);
    });
    std::printf("| %zu | %.0f | %s | %.1f | %zu | %.1f | %.1f | %zu |\n", bodies, wide, far ? "yes" : "no", points, near, build, boxes, a.size());
}

} // namespace

int main() {
    std::printf("| bodies | over | one at -1e6 | point_pairs, us | pairs | Grid::build, us | Grid::pairs, us | pairs |\n|---|---|---|---|---|---|---|---|\n");
    for (const size_t bodies : {size_t(1000), size_t(10000)})
        for (const float wide : {100.0f, 300.0f, 1000.0f, 4000.0f})
            for (const float far : {0.0f, -1e6f}) measure(bodies, wide, far);
}
