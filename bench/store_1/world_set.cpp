// What one World::set costs, by id and by the handle a query gives.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <vector>

#include "davinci/world.hpp"

namespace probe {
struct Pos {
    float x = 0, y = 0;
};
struct Vel {
    float x = 0, y = 0;
};
struct Selected {
    uint32_t by = 0;
};
struct Chunk {
    uint32_t n = 0;
};
} // namespace probe
DV_FIELDS(probe::Pos, x, y)
DV_FIELDS(probe::Vel, x, y)
DV_FIELDS(probe::Selected, by)
DV_SPARSE(probe::Selected)
DV_FIELDS(probe::Chunk, n)

using namespace dv;

namespace {

constexpr uint32_t kSets = 100000;

double median(std::vector<double> v) {
    std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
    return v[v.size() / 2];
}

struct Board {
    std::unique_ptr<World> w = World::create(0);
    std::vector<Id> ids, anywhere, near;

    Board(uint32_t n, bool ink) {
        std::vector<Id> going, next;
        while (ids.size() < n || !going.empty()) {
            for (int j = 0; j < 1000 && ids.size() < n; ++j) {
                const Id id = w->create();
                w->set(id, probe::Pos{});
                w->set(id, probe::Vel{});
                w->set(id, probe::Selected{});
                ids.push_back(id);
                for (int k = 1; ink && k < 9; ++k) {
                    next.push_back(w->create());
                    w->set(next.back(), probe::Chunk{});
                }
            }
            for (Id id : going) w->destroy(id);
            going.swap(next);
            next.clear();
            w->step();
        }
        uint64_t s = 42;
        for (uint32_t i = 0; i < kSets; ++i) {
            s ^= s >> 12, s ^= s << 25, s ^= s >> 27;
            anywhere.push_back(ids[size_t((s * 2685821657736338717ull >> 32) % n)]);
            near.push_back(ids[i % n]);
        }
    }

    template <class F> void time(const char* board, const char* what, size_t sets, F&& f) {
        std::vector<double> ns;
        for (int i = 0; i < 25; ++i) {
            const auto t = std::chrono::steady_clock::now();
            f(float(i));
            const double took = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t).count();
            if (i >= 5) ns.push_back(took / double(sets));
            w->step();
        }
        std::printf("RESULT %s;%s;%.2f\n", board, what, median(ns));
    }
};

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    struct Size {
        uint32_t n;
        bool ink;
        const char* name;
    };
    for (const Size& at : {Size{10000, false, "10,000 all there"}, Size{100000, false, "100,000 all there"}, Size{1000000, false, "1M all there"},
                           Size{1000000, true, "1M left by ink"}}) {
        Board b(at.n, at.ink);
        World& w = *b.w;
        b.time(at.name, "set, ids from anywhere", kSets, [&](float v) {
            for (Id id : b.anywhere) w.set(id, probe::Vel{v, v});
        });
        b.time(at.name, "set, ids made one after another", kSets, [&](float v) {
            for (Id id : b.near) w.set(id, probe::Vel{v, v});
        });
        b.time(at.name, "set of a sparse component, from anywhere", kSets, [&](float v) {
            for (Id id : b.anywhere) w.set(id, probe::Selected{uint32_t(v)});
        });
        b.time(at.name, "set in a query, by its handle", b.ids.size(), [&](float v) {
            w.query<const probe::Pos>().each([&](Handle h, const probe::Pos&) { w.set(h, probe::Vel{v, v}); });
        });
        for (Id id : b.anywhere)
            if (w.get<probe::Vel>(id)->x != 24 || w.get<probe::Selected>(id)->by != 24) return 1;
    }
    return 0;
}
