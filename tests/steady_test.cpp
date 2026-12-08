// Steady hash tables: resized a few buckets per change, storage zeroed by the system and given back a slice per change.
#include <doctest/doctest.h>

#include <algorithm>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "davinci/steady.hpp"

using namespace dv;

namespace {

// A value that counts how many of it are alive, so a test can tell every one is made and destroyed exactly once.
struct Counted {
    static inline int64_t alive = 0;
    std::string text;
    explicit Counted(std::string t = {}) : text(std::move(t)) { ++alive; }
    Counted(Counted&& o) noexcept : text(std::move(o.text)) { ++alive; }
    Counted(const Counted& o) : text(o.text) { ++alive; }
    Counted& operator=(const Counted&) = default;
    ~Counted() { --alive; }
};

using Entry64 = SteadyEntry<uint64_t, uint64_t, SteadySelf, std::hash<uint64_t>>;
using Core = SteadyCore<Entry64>;

} // namespace

TEST_CASE("steady: a map agrees with an unordered_map through growth, shrinking and moves, each value alive once") {
    Counted::alive = 0;
    {
        SteadyMap<uint64_t, Counted> map;
        std::unordered_map<uint64_t, std::string> ref;
        std::mt19937_64 rng(7);
        for (int round = 0; round < 600000; ++round) {
            bool grow = (round / 100000) % 2 == 0;
            uint64_t k = rng() % 400000;
            if (rng() % 100 < (grow ? 70u : 30u)) {
                auto [v, made] = map.try_emplace(k, std::to_string(round));
                CHECK(made == !ref.count(k));
                if (made) ref[k] = v->text;
            } else {
                CHECK(map.erase(k) == bool(ref.erase(k)));
            }
            if (round % 9973 == 0) {
                REQUIRE(map.size() == ref.size());
                REQUIRE(Counted::alive == int64_t(ref.size()));
                for (auto& [rk, rv] : ref) REQUIRE(map.find(rk)->text == rv);
                size_t seen = 0;
                map.for_each([&](uint64_t key, Counted& v) {
                    REQUIRE(ref.at(key) == v.text);
                    ++seen;
                });
                REQUIRE(seen == ref.size());
            }
        }
        size_t odd = map.erase_if([](uint64_t key, const Counted&) { return key % 2; });
        CHECK(odd == size_t(std::count_if(ref.begin(), ref.end(), [](auto& p) { return p.first % 2; })));
        CHECK(Counted::alive == int64_t(map.size()));
        map[12345].text = "set";
        CHECK(map.find(12345)->text == "set");
        map.clear();
        CHECK(map.empty());
        CHECK(Counted::alive == 0);
        map.try_emplace(1, "again");
    }
    CHECK(Counted::alive == 0);
}

TEST_CASE("steady: no change moves more than a few buckets, growing or shrinking") {
    HeapTables tables;
    SteadyHeap<Entry64> heap{tables};
    Core core;
    uint64_t most = 0;
    auto watch = [&](auto&& change) {
        uint64_t moved = core.moved, old_cap = core.old_cap;
        change();
        if (core.old_cap == old_cap && old_cap) most = std::max(most, core.moved - moved);
    };
    for (uint64_t k = 1; k <= 3000000; ++k) watch([&] { core.insert(heap, k); });
    CHECK(most <= Core::kMove);
    for (uint64_t k = 1; k <= 3000000; ++k) watch([&] { core.erase(heap, k); });
    CHECK(most <= Core::kMostPerChange);
    core.settle(heap, ~uint64_t(0));
    CHECK(core.bytes() <= Core::kMinCap * 2 * sizeof(Entry64));
    core.clear(heap);
}

TEST_CASE("steady: the next table is readied a page per insert left, paused by erases, and ready at the switch") {
    HeapTables tables;
    SteadyHeap<Entry64> heap{tables};
    Core core;
    uint64_t k = 1;
    while (k <= 100000 || !core.next) core.insert(heap, k++);
    uint64_t bytes = core.next_cap * sizeof(Entry64);
    CHECK(core.cap / 2 - core.used <= bytes / Core::kTouchPerChange);
    uint64_t touched = core.touched;
    for (int i = 0; i < 1000; ++i) core.erase(heap, --k);
    CHECK(core.touched == touched);
    for (uint64_t cap = core.cap; core.cap == cap; core.insert(heap, k++))
        if ((core.used + 1) * 2 > core.cap) CHECK(core.touched == bytes);
    core.clear(heap);
}

TEST_CASE("steady: a dropped table goes back a slice per change, and a set shrinks to fit") {
    SteadySet<uint64_t> set;
    for (uint64_t k = 1; k <= 2000000; ++k) CHECK(set.insert(k));
    CHECK(!set.insert(17));
    CHECK(set.size() == 2000000);
    size_t peak = set.bytes(), before = peak, most = 0;
    auto watch = [&] {
        size_t now = set.bytes();
        if (now < before) most = std::max(most, before - now);
        before = now;
    };
    for (uint64_t k = 1; k <= 2000000; ++k) {
        REQUIRE(set.erase(k));
        watch();
    }
    CHECK(set.empty());
    uint64_t calls = 0;
    for (; set.settling(); ++calls) {
        set.settle(HeapTables::kReleasePerChange / sizeof(uint64_t));
        watch();
    }
    CHECK(calls < 4000);
    CHECK(most <= HeapTables::kReleasePerChange + HeapTables::kMapAt);
    CHECK(set.bytes() < peak / 1000);
    std::unordered_set<uint64_t> ref;
    std::mt19937_64 rng(3);
    for (int i = 0; i < 100000; ++i) {
        uint64_t k = rng() % 50000;
        if (rng() % 2) CHECK(set.insert(k) == ref.insert(k).second);
        else CHECK(set.erase(k) == bool(ref.erase(k)));
    }
    size_t seen = 0;
    set.for_each([&](uint64_t k) {
        CHECK(ref.count(k));
        ++seen;
    });
    CHECK(seen == ref.size());
}
