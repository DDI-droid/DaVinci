// Hot paths of the store in isolation, for tuning: reads by id, sparse attach/detach, children, events.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "davinci/world.hpp"

namespace {

struct Pos {
    float x, y, z, rot, sx, sy;
};
struct Box {
    float a, b, c, d;
};
struct Mark {
    float r, g, b, a;
};
struct Kick {
    dv::Id target;
    float impulse;
};

} // namespace

DV_FIELDS(Pos, x, y, z, rot, sx, sy)
DV_FIELDS(Box, a, b, c, d)
DV_FIELDS(Mark, r, g, b, a)
DV_SPARSE(Mark)
DV_FIELDS(Kick, target, impulse)

using namespace dv;
using Clock = std::chrono::steady_clock;

static double us_since(Clock::time_point t0) { return std::chrono::duration<double, std::micro>(Clock::now() - t0).count(); }

template <class F> static double best(int reps, F&& f) {
    double b = 1e30;
    for (int i = 0; i < reps; ++i) {
        auto t0 = Clock::now();
        f();
        b = std::min(b, us_since(t0));
    }
    return b;
}

static long huge_kb() {
    std::ifstream f("/proc/self/smaps_rollup");
    std::string k;
    long v;
    while (f >> k) {
        if (k == "AnonHugePages:") {
            f >> v;
            return v;
        }
    }
    return -1;
}

volatile float g_sink;

int main(int argc, char** argv) {
    uint32_t n = argc > 1 ? uint32_t(std::atoi(argv[1])) : 1000000;
    auto w = World::create(0, size_t(64) << 30);
    Store& s = w->store();
    TypeId tp = w->type<Pos>(), tb = w->type<Box>(), tm = w->type<Mark>();
    TypeId key[2] = {std::min(tp, tb), std::max(tp, tb)};
    uint32_t table = s.table_for(key, 2);
    s.table_reserve(s.tables[table], n);
    s.refresh_bases(table);
    std::vector<Id> ids(n);
    std::mt19937 rng(1);
    for (uint32_t i = 0; i < n; ++i) {
        ids[i] = s.create_in(table);
        *static_cast<Pos*>(s.get(ids[i], tp)) = {float(i), 0, 0, 0, 1, 1};
    }
    for (uint32_t i = 1000; i < n; ++i) s.set_parent(ids[i], ids[rng() % 1000]);
    s.drain_log([](const StructOp&) {});
    s.drain_changes([](Id, TypeId, const void*) {});

    std::vector<Id> pick(100000);
    for (auto& p : pick) p = ids[rng() % n];
    double read = best(20, [&] {
        float sum = 0;
        for (Id e : pick) sum += static_cast<const Pos*>(s.get(e, tp))->x;
        g_sink = sum;
    });
    double loc_only = best(20, [&] {
        uint64_t sum = 0;
        for (Id e : pick) sum += s.loc(e)->row;
        g_sink = float(sum);
    });
    std::vector<Id> k10(pick.begin(), pick.begin() + 10000);
    Mark m{1, 1, 0, 1};
    double attach = best(20, [&] {
        for (Id e : k10) s.add(e, tm, &m);
        for (Id e : k10) s.remove(e, tm);
        s.drain_log([](const StructOp&) {});
    });
    double kids = best(20, [&] {
        float sum = 0;
        for (int g = 0; g < 100; ++g)
            for (Id c : s.kids(ids[uint32_t(g) * 7])) sum += static_cast<const Pos*>(s.get(c, tp))->x;
        g_sink = sum;
    }) / 100;
    w->on<Kick>([&](World&, Id, const Kick& k) { static_cast<Pos*>(s.get(k.target, tp))->sx += k.impulse; });
    double events = best(20, [&] {
        for (Id e : k10) w->emit(e, Kick{e, 0.5f});
        w->dispatch();
    });
    std::printf("n=%u huge_kb=%ld read_100k=%.1fus loc_only_100k=%.1fus attach_detach_10k=%.1fus children_per_parent=%.2fus events_10k=%.1fus\n", n,
                huge_kb(), read, loc_only, attach, kids, events);

    // The harness's per-frame churn: create and destroy 10k under parents, reparent 10k, attach and detach 10k.
    auto churn = [&](int frames) {
        std::vector<Id> made(10000);
        for (int f = 0; f < frames; ++f) {
            for (auto& m2 : made) {
                m2 = s.create_in(table, ids[rng() % 1000]);
            }
            for (Id e : made) s.destroy(e);
            for (int i = 0; i < 10000; ++i) s.set_parent(ids[1000 + rng() % (n - 1000)], ids[rng() % 1000]);
            for (Id e : k10) s.add(e, tm, &m);
            for (Id e : k10) s.remove(e, tm);
            s.drain_log([](const StructOp&) {});
            s.drain_changes([](Id, TypeId, const void*) {});
        }
    };
    for (int phase = 1; phase <= 3; ++phase) {
        churn(30);
        double r2 = best(10, [&] {
            float sum = 0;
            for (Id e : pick) sum += static_cast<const Pos*>(s.get(e, tp))->x;
            g_sink = sum;
        });
        double l2 = best(10, [&] {
            uint64_t sum = 0;
            for (Id e : pick) sum += s.loc(e)->row;
            g_sink = float(sum);
        });
        std::printf("after %d churn frames: huge_kb=%ld read_100k=%.1fus loc_only_100k=%.1fus\n", phase * 30, huge_kb(), r2, l2);
    }
    return 0;
}
