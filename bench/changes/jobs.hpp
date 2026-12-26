#pragma once
#include <vector>

#include "davinci/framework.hpp"

// What the bench and the agents' system it compiles both name: the components that are looped over, and what a turn does.
namespace changes_bench {

struct Small {
    float value;
};
struct Big {
    float values[64];
};
// As Small, but sparse.
struct Loose {
    float value;
};
struct In1000 {};
struct In10000 {};
struct In100000 {};

enum Kind : uint32_t { kPlacement, kSmall, kBig, kLoose };
enum How : uint32_t { kEach, kTracked, kWrite, kSet };

// One turn's loop: over which component of how many entities, how, which row it changes first and every how many after that.
struct Job {
    uint32_t kind = 0, rows = 0, how = 0, first = 0, every = 0;
};

inline void change(dv::Placement& p) { p.pos.x += 1; }
inline void change(Small& s) { s.value += 1; }
inline void change(Loose& s) { s.value += 1; }
inline void change(Big& b) { b.values[63] += 1; }

template <class In, class T> void loop(dv::World& w, const Job& job) {
    uint32_t left = job.first;
    const uint32_t every = job.every;
    const auto due = [&] {
        if (--left) return false;
        left = every;
        return true;
    };
    if (job.how == kEach) return w.query<const In, T>().each([&](dv::Id, const In&, T& v) { if (due()) change(v); });
    if (job.how == kTracked) return w.query<const In, T>().each_tracked([&](dv::Id, const In&, dv::Mut<T> v) { if (due()) change(*v); });
    std::vector<dv::Id> ids;
    w.query<const In>().each([&](dv::Id e, const In&) { ids.push_back(e); });
    if (job.how == kWrite)
        for (dv::Id e : ids) {
            T& v = *w.write<T>(e);
            if (due()) change(v);
        }
    if (job.how == kSet)
        for (dv::Id e : ids) {
            T v = *w.get<T>(e);
            if (due()) change(v);
            w.set(e, v);
        }
}

template <class In> void loop_over(dv::World& w, const Job& job) {
    if (job.kind == kPlacement) loop<In, dv::Placement>(w, job);
    if (job.kind == kSmall) loop<In, Small>(w, job);
    if (job.kind == kBig) loop<In, Big>(w, job);
    if (job.kind == kLoose) loop<In, Loose>(w, job);
}

inline void run(dv::World& w, const Job& job) {
    if (job.rows == 1000) loop_over<In1000>(w, job);
    if (job.rows == 10000) loop_over<In10000>(w, job);
    if (job.rows == 100000) loop_over<In100000>(w, job);
}

} // namespace changes_bench

DV_FIELDS(changes_bench::Small, value)
DV_FIELDS(changes_bench::Big, values)
DV_FIELDS(changes_bench::Loose, value)
DV_SPARSE(changes_bench::Loose)
DV_TAG(changes_bench::In1000)
DV_TAG(changes_bench::In10000)
DV_TAG(changes_bench::In100000)
DV_FIELDS(changes_bench::Job, kind, rows, how, first, every)
DV_LOCAL(changes_bench::Job)
