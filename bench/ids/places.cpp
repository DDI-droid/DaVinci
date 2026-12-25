// How a permanent id finds its row: today's table with an entry per id, runs of ids that share an entry, and what the Rust stores do.
// Time to read a value by id, to add and delete, and the bytes per live id after ink has used up ids for elements that are gone.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "davinci/store.hpp"

#if defined(__linux__)
#include <sys/mman.h>
#endif

using namespace dv;

namespace {

double now_us() { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

constexpr size_t kPageBytes = size_t(16) << 10;

// Zeroed pages that never move, 16 KB each and carved from 2 MB blocks as the store does it.
struct PagePool {
    std::vector<std::byte*> blocks, spare;
    size_t left = 0, used = 0;
    std::byte* take() {
        used += kPageBytes;
        if (!spare.empty()) {
            std::byte* p = spare.back();
            spare.pop_back();
            std::memset(p, 0, kPageBytes);
            return p;
        }
        if (!left) {
            auto* b = static_cast<std::byte*>(std::aligned_alloc(Arena::kHuge, Arena::kHuge));
#if defined(__linux__)
            madvise(b, Arena::kHuge, MADV_HUGEPAGE);
#endif
            std::memset(b, 0, Arena::kHuge);
            blocks.push_back(b);
            left = Arena::kHuge;
        }
        left -= kPageBytes;
        return blocks.back() + left;
    }
    ~PagePool() {
        for (std::byte* b : blocks) std::free(b);
    }
};

// An array over PagePool pages, indexed through a directory.
template <class T> struct Paged {
    static constexpr uint32_t kPer = uint32_t(kPageBytes / sizeof(T));
    static_assert((kPer & (kPer - 1)) == 0);
    PagePool& pool;
    std::vector<T*> at;
    explicit Paged(PagePool& p) : pool(p) {}
    void ensure(uint32_t i) {
        while (i / kPer >= at.size()) at.push_back(reinterpret_cast<T*>(pool.take()));
    }
    T& operator[](uint32_t i) const { return at[i / kPer][i % kPer]; }
};

struct Table8 {
    SteadyCore<IdEntry> core;
    HeapTables heap;
    uint32_t find(uint64_t k) const {
        const IdEntry* e = core.entry(k);
        return e ? e->slot : 0;
    }
    void insert(uint64_t k, uint32_t v) { core.insert(SteadyHeap<IdEntry>{heap}, k, v); }
    void erase(uint64_t k) { core.erase(SteadyHeap<IdEntry>{heap}, k); }
    ~Table8() { core.clear(SteadyHeap<IdEntry>{heap}); }
};

// Rows in blocks of 1024, so a row's place is four bytes: the block and the row inside it. Block 0 belongs to no table.
struct Blocks {
    static constexpr uint32_t kBits = 10, kRows = 1u << kBits;
    std::vector<Loc> all{Loc{}};
    std::vector<std::vector<uint32_t>> of = std::vector<std::vector<uint32_t>>(4);
    uint32_t place(Loc l) {
        auto& v = of[l.table];
        while (l.row >= v.size() * kRows) {
            all.push_back({l.table, uint32_t(v.size() * kRows)});
            v.push_back(uint32_t(all.size() - 1));
        }
        return v[l.row >> kBits] << kBits | (l.row & (kRows - 1));
    }
    Loc loc(uint32_t p) const {
        Loc l = all[p >> kBits];
        l.row += p & (kRows - 1);
        return l;
    }
};

// Today: id -> slot -> the slot's id and row.
struct PerId {
    static std::string name() { return "an entry per id (today)"; }
    PagePool pool;
    Table8 index;
    Paged<Id> ids{pool};
    Paged<Loc> locs{pool};
    std::vector<uint32_t> free;
    uint32_t next = 1;
    Loc loc(Id id) const {
        uint32_t s = index.find(id.v);
        return s ? locs[s] : Loc{};
    }
    void set(Id id, Loc l) { locs[index.find(id.v)] = l; }
    void add(Id id, Loc l) {
        uint32_t s = next;
        if (free.empty()) ++next;
        else s = free.back(), free.pop_back();
        ids.ensure(s);
        locs.ensure(s);
        ids[s] = id;
        locs[s] = l;
        index.insert(id.v, s);
    }
    void remove(Id id) {
        uint32_t s = index.find(id.v);
        ids[s] = Id{};
        index.erase(id.v);
        free.push_back(s);
    }
    size_t bytes() const { return pool.used + index.core.bytes(); }
};

// Ids made one after another share one entry: `Run` of them stand side by side, each with its row, in 4 or 8 bytes.
template <uint32_t Run, class Place> struct Runs {
    static std::string name() { return "an entry per " + std::to_string(Run) + " ids, " + std::to_string(sizeof(Place)) + " B each"; }
    PagePool pool;
    Table8 index;
    Paged<Place> places{pool};
    std::vector<uint64_t> first{0};
    std::vector<uint32_t> live{0}, free;
    Blocks blocks;
    static uint64_t key(Id id) { return id.v / Run + 1; }
    uint32_t slot(Id id) const { return index.find(key(id)) * Run | (id.v & (Run - 1)); }
    Place pack(Loc l) {
        if constexpr (sizeof(Place) == 4) return blocks.place(l);
        else return l;
    }
    Loc loc(Id id) const {
        uint32_t r = index.find(key(id));
        if (!r) return {};
        Place p = places[r * Run | uint32_t(id.v & (Run - 1))];
        if constexpr (sizeof(Place) == 4) return blocks.loc(p);
        else return p;
    }
    void set(Id id, Loc l) { places[slot(id)] = pack(l); }
    void add(Id id, Loc l) {
        uint32_t r = index.find(key(id));
        if (!r) {
            if (free.empty()) {
                r = uint32_t(first.size());
                first.push_back(0);
                live.push_back(0);
            } else {
                r = free.back();
                free.pop_back();
            }
            places.ensure(r * Run + Run - 1);
            first[r] = id.v & ~uint64_t(Run - 1);
            index.insert(key(id), r);
        }
        ++live[r];
        places[r * Run | uint32_t(id.v & (Run - 1))] = pack(l);
    }
    void remove(Id id) {
        uint32_t r = index.find(key(id));
        places[r * Run | uint32_t(id.v & (Run - 1))] = Place{};
        if (--live[r]) return;
        index.erase(key(id));
        free.push_back(r);
    }
    size_t bytes() const { return pool.used + index.core.bytes() + first.size() * 12 + blocks.all.size() * 12; }
};

// The runs hold a slot, and the slot its row: one step more, but the slots stay packed whatever ids are gone.
template <uint32_t Run> struct RunsToSlots {
    static std::string name() { return "an entry per " + std::to_string(Run) + " ids, then a slot"; }
    Runs<Run, uint32_t> runs;
    PagePool pool;
    Paged<Loc> locs{pool};
    std::vector<uint32_t> free;
    uint32_t next = 1;
    uint32_t& slot(Id id) const { return runs.places[runs.slot(id)]; }
    Loc loc(Id id) const { return locs[slot(id)]; }
    void set(Id id, Loc l) { locs[slot(id)] = l; }
    void add(Id id, Loc l) {
        uint32_t s = next;
        if (free.empty()) ++next;
        else s = free.back(), free.pop_back();
        locs.ensure(s);
        locs[s] = l;
        runs.add(id, Loc{});
        slot(id) = s;
    }
    void remove(Id id) {
        free.push_back(slot(id));
        runs.remove(id);
    }
    size_t bytes() const { return pool.used + runs.bytes(); }
};

// As hecs: the id holds an index into 12-byte records; it reuses indexes, which our ids can't. Only for comparison.
struct Records12 {
    static std::string name() { return "12 B records by index (hecs)"; }
    struct Rec {
        uint32_t generation;
        Loc loc;
    };
    std::vector<Rec> recs;
    Loc loc(Id id) const {
        uint64_t i = id.counter();
        return i < recs.size() && recs[i].generation == id.device() ? recs[i].loc : Loc{};
    }
    void set(Id id, Loc l) { recs[id.counter()].loc = l; }
    void add(Id id, Loc l) {
        if (id.counter() >= recs.size()) recs.resize(id.counter() + 1);
        recs[id.counter()].loc = l;
    }
    void remove(Id id) { recs[id.counter()].loc = Loc{}; }
    size_t bytes() const { return recs.capacity() * sizeof(Rec); }
};

// As shipyard: pages of 8 bytes by index, one such array for each type.
struct Sparse8 {
    static std::string name() { return "8 B by index, paged (shipyard)"; }
    PagePool pool;
    Paged<Loc> at{pool};
    Loc loc(Id id) const { return id.counter() / Paged<Loc>::kPer < at.at.size() ? at[uint32_t(id.counter())] : Loc{}; }
    void set(Id id, Loc l) { at[uint32_t(id.counter())] = l; }
    void add(Id id, Loc l) {
        at.ensure(uint32_t(id.counter()));
        at[uint32_t(id.counter())] = l;
    }
    void remove(Id id) { at[uint32_t(id.counter())] = Loc{}; }
    size_t bytes() const { return pool.used; }
};

struct Value {
    float x, y, z, rot, sx, sy;
};

float g_sink = 0;

double p50(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

template <class C> void time_it(uint32_t n) {
    C c;
    std::vector<Value> rows(size_t(n) + 20000);
    for (size_t i = 0; i < rows.size(); ++i) rows[i].x = float(i % 7);
    std::byte* bases[4] = {nullptr, reinterpret_cast<std::byte*>(rows.data()), nullptr, nullptr};
    for (uint32_t i = 0; i < n; ++i) c.add(Id(0, i + 1), {1, i});
    std::mt19937 rng(5);
    std::vector<double> read, few, churn;
    std::vector<Id> ids(100000), some(7000);
    uint64_t next = n + 1;
    for (int f = 0; f < 60; ++f) {
        for (Id& id : ids) id = Id(0, rng() % n + 1);
        for (Id& id : some) id = Id(0, rng() % n + 1);
        auto sum = [&](const std::vector<Id>& of) {
            float s = 0;
            double t = now_us();
            for (Id id : of) {
                Loc l = c.loc(id);
                s += reinterpret_cast<const Value*>(bases[l.table])[l.row].x;
            }
            g_sink += s;
            return now_us() - t;
        };
        read.push_back(sum(ids));
        few.push_back(sum(some));
        double t = now_us();
        for (uint32_t i = 0; i < 10000; ++i) c.add(Id(0, next + i), {1, n + i});
        for (uint32_t i = 0; i < 10000; ++i) c.remove(Id(0, next + i));
        churn.push_back(now_us() - t);
        next += 10000;
    }
    std::printf("| %s | %.2f | %.2f | %.1f | %.1f |\n", C::name().c_str(), p50(read) / 100, p50(few) / 7, p50(churn) / 10, double(c.bytes()) / n);
}

// Every `per`-th id stays; the ones between are deleted some steps later, as the pieces of an ink stroke are.
template <class C> double bytes_after(uint32_t live, uint32_t per) {
    C c;
    std::vector<Id> later;
    uint64_t next[4] = {1, 1, 1, 1};
    for (uint32_t i = 0; i < live; ++i) {
        uint16_t d = uint16_t(i / 50 % 4);
        for (uint32_t k = 0; k < per; ++k) {
            Id id(d, next[d]++);
            c.add(id, {1, i});
            if (k) later.push_back(id);
        }
        if (later.size() < 600000) continue;
        for (size_t j = 0; j < 300000; ++j) c.remove(later[j]);
        later.erase(later.begin(), later.begin() + 300000);
    }
    for (Id id : later) c.remove(id);
    return double(c.bytes()) / live;
}

template <class... C> void all(uint32_t n) {
    std::printf("| Way | read 100k at random, ns each | read 7k at random, ns each | add and delete, ns each pair | bytes per id |\n|---|---|---|---|---|\n");
    (time_it<C>(n), ...);
}

template <class... C> void memory() {
    std::printf("\nBytes per live id when one id in so many stays, 200k staying:\n\n| Way | 1 in 1 | 1 in 9 (ink) | 1 in 100 |\n|---|---|---|---|\n");
    (std::printf("| %s | %.0f | %.0f | %.0f |\n", C::name().c_str(), bytes_after<C>(200000, 1), bytes_after<C>(200000, 9), bytes_after<C>(200000, 100)), ...);
}

} // namespace

int main(int argc, char** argv) {
    uint32_t n = argc > 1 ? uint32_t(std::atoi(argv[1])) : 1000000;
    std::printf("%u ids\n\n", n);
    all<PerId, Runs<16, uint32_t>, Runs<64, uint32_t>, Runs<64, Loc>, Runs<256, uint32_t>, Runs<256, Loc>, Runs<1024, uint32_t>, RunsToSlots<64>, Records12, Sparse8>(n);
    memory<PerId, Runs<16, uint32_t>, Runs<64, uint32_t>, Runs<64, Loc>, Runs<256, uint32_t>, Runs<256, Loc>, Runs<1024, uint32_t>, RunsToSlots<64>>();
    return g_sink == 12345.f;
}
