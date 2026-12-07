#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>
#include "bodies.h"

using TickFn = void (*)(Body*, int, const Seg*, int, float);

inline double dv_now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Pct { double p50, p99, mean; size_t n; };

inline Pct dv_pct(std::vector<double> v) {
    Pct r{0, 0, 0, v.size()};
    if (v.empty()) return r;
    std::sort(v.begin(), v.end());
    size_t n = v.size();
    r.p50 = v[(n - 1) / 2];
    size_t i99 = (size_t)std::ceil(0.99 * n);
    r.p99 = v[std::min(n - 1, i99 ? i99 - 1 : 0)];
    for (double x : v) r.mean += x;
    r.mean /= n;
    return r;
}

inline void dv_run_ticks(const char* label, TickFn fn, int ticks) {
    static Body b[10000];
    static Seg s[1000];
    dv_init(b, 10000, s, 1000);
    std::vector<double> ms;
    double cs5 = 0;
    for (int t = 0; t < ticks; ++t) {
        double t0 = dv_now_ms();
        fn(b, 10000, s, 1000, 1.f / 60.f);
        ms.push_back(dv_now_ms() - t0);
        if (t == 4) cs5 = dv_checksum(b, 10000);
    }
    Pct p = dv_pct(ms);
    printf("TICK %-14s ticks=%d p50=%.3fms p99=%.3fms mean=%.3fms checksum5=%.4f\n", label, ticks, p.p50, p.p99, p.mean, cs5);
}
