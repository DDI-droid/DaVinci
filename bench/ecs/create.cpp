// Making entities of 3 and 8 components: a create and a set for each, against one call with the values.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>

#include "davinci/world.hpp"

using namespace dv;

namespace bench {
struct A { float x, y, z, w; };
struct B { float x, y, z, w; };
struct C { float x, y, z, w; };
struct D { float x, y, z, w; };
struct E { float x, y, z, w; };
struct F { float x, y, z, w; };
struct G { float x, y, z, w; };
struct H { float x, y, z, w; };
} // namespace bench

DV_FIELDS(bench::A, x, y, z, w)
DV_FIELDS(bench::B, x, y, z, w)
DV_FIELDS(bench::C, x, y, z, w)
DV_FIELDS(bench::D, x, y, z, w)
DV_FIELDS(bench::E, x, y, z, w)
DV_FIELDS(bench::F, x, y, z, w)
DV_FIELDS(bench::G, x, y, z, w)
DV_FIELDS(bench::H, x, y, z, w)

namespace {

// What a board holds before a step adds to it.
constexpr size_t kBoard = 10'000;
constexpr size_t kLoad = 1'000'000;

double now_ns() { return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// The mean of the middle half, since one entity takes less than some clocks' tick.
double middle(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    double sum = 0;
    const size_t from = v.size() / 4, to = std::max(from + 1, v.size() - from);
    for (size_t i = from; i < to; ++i) sum += v[i];
    return sum / double(to - from);
}

template <bool OneCall, class... Cs> void make(World& w, std::vector<Id>& out) {
    for (size_t i = 0; i < out.size(); ++i) {
        const float x = float(i);
        if constexpr (OneCall) {
            out[i] = w.create({}, Cs{x, x, x, x}...);
        } else {
            out[i] = w.create();
            (w.set(out[i], Cs{x, x, x, x}), ...);
        }
    }
}

template <class Make> double timed(Make&& make) {
    const double from = now_ns();
    make();
    return now_ns() - from;
}

// Nanoseconds per entity: n made in one step of a board that stands, or a whole board made at once.
template <bool OneCall, class... Cs> double per_entity(size_t n, int reps) {
    std::vector<Id> made(n);
    std::vector<double> ns;
    if (n == kLoad) {
        for (int rep = 0; rep < reps; ++rep) {
            auto w = World::create(0);
            ns.push_back(timed([&] { make<OneCall, Cs...>(*w, made); }));
        }
        return middle(ns) / double(n);
    }
    auto w = World::create(0);
    std::vector<Id> board(kBoard);
    make<OneCall, Cs...>(*w, board);
    w->step();
    for (int rep = 0; rep < reps; ++rep) {
        ns.push_back(timed([&] { make<OneCall, Cs...>(*w, made); }));
        for (Id e : made) w->destroy(e);
        w->step();
    }
    return middle(ns) / double(n);
}

template <class... Cs> void compare(double clock) {
    constexpr std::pair<size_t, int> kRuns[] = {{1, 20001}, {10'000, 201}, {kLoad, 9}};
    for (const auto& [n, reps] : kRuns) {
        const double each = per_entity<false, Cs...>(n, reps) - clock / double(n), one = per_entity<true, Cs...>(n, reps) - clock / double(n);
        std::printf("%zu components, %7zu entities (ns each): create and a set for each %6.1f, one call %6.1f, %.2f times as fast\n", sizeof...(Cs), n, each, one,
                    each / one);
    }
}

} // namespace

int main() {
    std::vector<double> nothing;
    for (int i = 0; i < 20001; ++i) nothing.push_back(timed([] {}));
    const double clock = middle(nothing);
    using namespace bench;
    compare<A, B, C>(clock);
    compare<A, B, C, D, E, F, G, H>(clock);
}
