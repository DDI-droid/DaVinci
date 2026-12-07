#pragma once
#include <string>
#include "harness.h"

// Per-tick timing with checksums after tick 1 and tick 3, plus host calls per tick when counted.
template <class Init, class Step, class Sum>
inline void dv_bench(const std::string& label, int nb, int ticks, Init init, Step step, Sum sum, long (*calls)() = nullptr) {
    init();
    long c0 = calls ? calls() : 0;
    std::vector<double> ms;
    double cs1 = 0, cs3 = 0;
    for (int t = 0; t < ticks; ++t) {
        double t0 = dv_now_ms();
        step();
        ms.push_back(dv_now_ms() - t0);
        if (t == 0) cs1 = sum();
        if (t == 2) cs3 = sum();
    }
    long per = calls ? (calls() - c0) / ticks : -1;
    Pct p = dv_pct(ms);
    printf("TICK2 %-20s nb=%-6d ticks=%-3d p50=%10.3fms p99=%10.3fms mean=%10.3fms cs1=%.4f cs3=%.4f calls/tick=%ld\n", label.c_str(), nb,
           ticks, p.p50, p.p99, p.mean, cs1, cs3, per);
}
