// A group of 1,000 strokes moved once per step: the walk that passes its placement on, timed inside the step, and the whole step.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <unordered_set>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/world.hpp"

namespace dv::board {
extern double g_walk_us;
}

using namespace dv;

namespace {

constexpr uint32_t kGroup = 1000, kWarmUp = 20, kSteps = 120;

struct Rng {
    uint64_t s = 42;
    uint32_t below(uint32_t n) {
        s ^= s >> 12, s ^= s << 25, s ^= s >> 27;
        return uint32_t((s * 2685821657736338717ull >> 32) % n);
    }
};

double median(std::vector<double> v) {
    std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
    return v[v.size() / 2];
}

// What a real program does between two steps: other memory takes the caches.
void use_other_memory() {
    static std::vector<uint64_t> other((size_t(64) << 20) / 8);
    for (size_t i = 0; i < other.size(); i += 8) ++other[i];
}

struct Board {
    std::unique_ptr<World> w = World::create(0);
    board::Library lib{*w};
    Id root = lib.open();
    std::vector<Id> strokes;
    std::unordered_set<uint64_t> grouped;
    Rng r;

    // With ink, each stroke brings eight chunks that go a step later, so 1 id in 9 stays.
    Board(uint32_t n, bool ink) {
        Store& s = w->store();
        const TypeId place = w->type<Placement>(), bounds = w->type<Bounds>();
        const TypeId both[2] = {std::min(place, bounds), std::max(place, bounds)};
        const uint32_t stroke_table = s.table_for(both, 2), chunk_table = s.table_for(&place, 1);
        const uint32_t side = uint32_t(40 * std::sqrt(double(n)));
        const Bounds box{{0, 0, 0}, {20, 20, 0}};
        std::vector<Id> going, next;
        while (strokes.size() < n || !going.empty()) {
            for (int j = 0; j < 1000 && strokes.size() < n; ++j) {
                const Id id = s.create_in(stroke_table, root);
                Placement p;
                p.pos = {double(r.below(side)), double(r.below(side)), 0};
                s.add(id, place, &p);
                s.add(id, bounds, &box);
                strokes.push_back(id);
                for (int k = 1; ink && k < 9; ++k) next.push_back(s.create_in(chunk_table));
            }
            for (Id id : going) s.destroy(id);
            going.swap(next);
            next.clear();
            s.drain_log([](const StructOp&) {});
            s.drain_changes([](Id, TypeId, const void*) {});
        }
        lib.update_all();
        for (int i = 0; i < 4; ++i) w->step();
    }

    // Strokes drawn one after another, or anywhere on the board.
    Id group(bool in_a_row) {
        const Id g = w->create(root);
        w->set(g, Placement{});
        for (uint32_t i = 0, at = uint32_t(strokes.size() / 2); i < kGroup; ++i) {
            while (grouped.count(strokes[at].v)) at = in_a_row ? at + 1 : r.below(uint32_t(strokes.size()));
            grouped.insert(strokes[at].v);
            w->set_parent(strokes[at], g);
            at = in_a_row ? at + 1 : r.below(uint32_t(strokes.size()));
        }
        w->step();
        return g;
    }

    void move(Id g, const char* board, const char* members, bool quiet) {
        std::vector<double> walk, step;
        for (uint32_t f = 0; f < kSteps; ++f) {
            Placement p = *w->get<Placement>(g);
            p.pos.x += 5;
            w->set(g, p);
            if (!quiet) use_other_memory();
            board::g_walk_us = 0;
            const auto t = std::chrono::steady_clock::now();
            w->step();
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count();
            if (f >= kWarmUp) walk.push_back(board::g_walk_us), step.push_back(us);
        }
        std::printf("RESULT %s, %s, %s;walk;%.2f\nRESULT %s, %s, %s;whole step;%.2f\n", board, members, quiet ? "steps only" : "other work between steps",
                    median(walk), board, members, quiet ? "steps only" : "other work between steps", median(step));
    }
};

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    for (bool large : {false, true}) {
        Board b(large ? 1000000 : 10000, large);
        const char* board = large ? "1M left by ink" : "10,000 all there";
        const Id row = b.group(true), anywhere = b.group(false);
        for (bool quiet : {true, false}) {
            b.move(row, board, "drawn in a row", quiet);
            b.move(anywhere, board, "from anywhere", quiet);
        }
        const size_t want = 2 * kGroup;
        if (b.grouped.size() != want || b.w->kids(row).size() != kGroup || b.w->kids(anywhere).size() != kGroup) return 1;
    }
    return 0;
}
