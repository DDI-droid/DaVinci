// Real strokes, made as ink.cpp makes them on an open board: what the store holds for each, and the time to make one. Built once per commit, see store-1.yml.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include "davinci/arena.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/store.hpp"
#include "davinci/world.hpp"

using namespace dv;

namespace {

struct Held {
    size_t heap = 0, places = 0, members = 0, arrays = 0, ids = 0;
    size_t total() const { return heap + places + members + arrays + ids; }
};

// Bytes written of the arrays that stand in ranges, which the heap doesn't count.
template <class T> size_t in_ranges(const T& t) {
    size_t b = 0;
    if (t.ids_reserved) b += t.tail.high * sizeof(Id);
    if constexpr (requires { t.slots_reserved; })
        if (t.slots_reserved) b += t.tail.high * sizeof(uint32_t);
    if constexpr (requires { t.links_reserved; })
        if (t.links_reserved) b += t.tail.high * sizeof(*t.links);
    for (uint32_t i = 0; i < t.ntypes; ++i)
        if (t.cols[i].reserved) b += size_t(t.tail.high) * t.cols[i].elem;
    return b;
}

// The id table once it is large enough to stand in a range.
template <class S> size_t id_table(S& s) {
    auto in_range = [&](const auto& ids) {
        size_t b = 0;
        for (auto [t, cap] : {std::pair(ids.tab, ids.cap), std::pair(ids.old, ids.old_cap), std::pair(ids.next, ids.next_cap)})
            b += t && s.arena->in_ranges(t) ? cap * sizeof(*t) : 0;
        return b;
    };
    if constexpr (requires { s.id_table; }) return in_range(s.id_table);
    else return in_range(s.index);
}

template <class S> Held held(S& s) {
    s.log.free(s.arena);
    Held h;
    h.heap = s.arena->used();
    for (auto* p : s.pages.at) h.places += p ? sizeof(*p) : 0;
    for (size_t i = 0; i < s.pools.n; ++i)
        for (auto* m : s.pools[i].member.at) h.members += m ? sizeof(*m) : 0;
    for (size_t i = 0; i < s.tables.n; ++i) h.arrays += in_ranges(s.tables[i]);
    for (size_t i = 0; i < s.pools.n; ++i) {
        const auto& p = s.pools[i];
        h.arrays += p.data_reserved ? size_t(p.tail.high) * p.elem : 0;
        h.arrays += p.owner_reserved ? size_t(p.tail.high) * sizeof(Id) : 0;
        if constexpr (requires { p.owner_slot_reserved; }) h.arrays += p.owner_slot_reserved ? size_t(p.tail.high) * 4 : 0;
    }
    h.ids = id_table(s);
    return h;
}

// Whether the entity still has a sparse component; main's store has no quick answer.
template <class S> bool has_sparse(S& s, Id id) {
    for (size_t i = 0; i < s.pools.n; ++i)
        if (s.has(id, s.pools[i].type)) return true;
    return false;
}

using Shape = std::vector<ink::Sample>;

// A curving path of the Pencil at 240 samples a second.
Shape shape(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<float> noise(0, 1);
    Shape out;
    float x = 0, y = 0, heading = 0.1f * float(seed);
    for (size_t i = 0; i < n; ++i) {
        const float t = float(i) / 240.f, speed = 40 + 400 * std::sin(3.14159f * float(i) / float(n));
        heading += 0.02f * std::sin(9 * t);
        x += speed / 240.f * std::cos(heading);
        y += speed / 240.f * std::sin(heading);
        out.push_back({x + 0.03f * noise(rng), y + 0.03f * noise(rng), 0.4f + 0.005f * noise(rng), 1000 * t});
    }
    return out;
}

std::vector<Shape> shapes(size_t n) {
    std::vector<Shape> out;
    for (uint32_t seed = 1; seed <= 64; ++seed) out.push_back(shape(n, seed));
    return out;
}

double median(std::vector<double> v) {
    std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
    return v[v.size() / 2];
}

double ns_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t).count(); }

struct Board {
    std::unique_ptr<World> w = World::create(0);
    board::Library lib{*w};
    Id root = lib.open();
    std::vector<Shape> dots = shapes(3), lines = shapes(60);
    std::mt19937 rng{42};
    uint64_t made = 0;

    void steps(int n) {
        for (int i = 0; i < n; ++i) w->step();
    }
    Placement anywhere() {
        Placement p;
        p.pos = {double(rng() % 40000), double(rng() % 40000), 0};
        return p;
    }
    Id stroke(const std::vector<Shape>& of) {
        const Id id = ink::create(*w, of[made++ % of.size()], {}, {}, anywhere(), root);
        if (!id) std::abort();
        return id;
    }
    void erase(std::vector<Id>& ids) {
        for (Id id : ids) w->destroy(id);
        ids.clear();
    }
};

// Strokes made 1,000 a step until each size stays; 1 in `keep` stays and the others are erased a step later.
void bytes(uint64_t keep) {
    Board b;
    b.steps(900);
    const Held before = held(b.w->store());
    std::vector<Id> last, now;
    size_t stay = 0;
    for (size_t size : {100000, 500000, 900000, 1000000}) {
        while (stay < size) {
            for (int i = 0; i < 1000 && stay < size; ++i) {
                const Id id = b.stroke(b.dots);
                if (b.made % keep == 0) ++stay;
                else now.push_back(id);
            }
            b.erase(last);
            last.swap(now);
            b.steps(1);
        }
        b.erase(last);
        b.steps(900);
        const Held h = held(b.w->store());
        size_t strokes = 0, sparse = 0;
        b.w->query<const ink::Stroke, const input::Erasable>().each([&](Id id, const ink::Stroke& s, const input::Erasable&) {
            strokes += s.complete;
            sparse += has_sparse(b.w->store(), id);
        });
        if (strokes != size) std::abort();
        const double n = double(size);
        std::printf("BYTES 1 in %llu stays, %zu strokes | heap %.1f places %.1f members %.1f arrays %.1f id table %.1f | total %.2f | with a sparse component %zu\n",
                    (unsigned long long)keep, size, double(h.heap - before.heap) / n, double(h.places - before.places) / n, double(h.members - before.members) / n,
                    double(h.arrays - before.arrays) / n, double(h.ids - before.ids) / n, double(h.total() - before.total()) / n, sparse);
    }
}

void result(const char* board, const char* row, const std::vector<double>& ns) { std::printf("RESULT %s;%s;%.1f\n", board, row, median(ns)); }

void at_once(Board& b, const char* board, const std::vector<Shape>& of, const char* what, size_t each) {
    std::vector<double> make, with_step;
    std::vector<Id> ids;
    for (int round = 0; round < 60; ++round) {
        const auto t = std::chrono::steady_clock::now();
        for (size_t i = 0; i < each; ++i) ids.push_back(b.stroke(of));
        const double made = ns_since(t) / double(each);
        b.steps(1);
        const double stepped = ns_since(t) / double(each);
        b.erase(ids);
        b.steps(2);
        if (round >= 10) make.push_back(made), with_step.push_back(stepped);
    }
    char row[96];
    std::snprintf(row, sizeof(row), "made at once, %s", what);
    result(board, row, make);
    std::snprintf(row, sizeof(row), "made at once, %s, with the step after", what);
    result(board, row, with_step);
}

// Fifty strokes begun together, four samples a step each, until all are finished.
void drawn(Board& b, const char* board) {
    std::vector<double> all;
    std::vector<Id> ids;
    for (int round = 0; round < 40; ++round) {
        const auto t = std::chrono::steady_clock::now();
        for (int i = 0; i < 50; ++i) ids.push_back(ink::begin(*b.w, {}, {}, b.anywhere(), b.root));
        for (size_t at = 0; at < 60; at += 4) {
            for (size_t i = 0; i < ids.size(); ++i) ink::add(*b.w, ids[i], std::span<const ink::Sample>(b.lines[i % b.lines.size()]).subspan(at, 4));
            b.steps(1);
        }
        for (Id id : ids) ink::end(*b.w, id);
        b.steps(1);
        const double each = ns_since(t) / double(ids.size());
        for (Id id : ids)
            if (!b.w->get<ink::Stroke>(id)->complete) std::abort();
        b.erase(ids);
        b.steps(2);
        if (round >= 5) all.push_back(each);
    }
    result(board, "drawn with the Pencil, 60 samples in 15 steps", all);
}

void time_making() {
    for (size_t size : {10000, 1000000}) {
        Board b;
        for (size_t i = 0; i < size; ++i) {
            b.stroke(b.dots);
            if (i % 1000 == 999) b.steps(1);
        }
        b.steps(300);
        const char* board = size == 10000 ? "10,000 strokes there" : "1M strokes there";
        at_once(b, board, b.dots, "3 samples", 1000);
        at_once(b, board, b.lines, "60 samples", 200);
        drawn(b, board);
    }
}

} // namespace

// With a number, what strokes hold when 1 in that many stays; without, the time to make one.
int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc > 1) {
        setenv("DV_NO_HUGEPAGES", "1", 1);
        bytes(uint64_t(std::atoi(argv[1])));
    } else {
        time_making();
    }
    return 0;
}
