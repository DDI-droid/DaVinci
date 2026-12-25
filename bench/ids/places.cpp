// How a permanent id finds its row: today's table with an entry per id, runs of ids that share an entry, a directory over the counter, and what the Rust stores do.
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

void dv::fatal(const char* fmt, ...) {
    std::puts(fmt);
    std::abort();
}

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

// The numbers of runs come one after another; a multiply spreads them evenly, so few share a bucket.
struct SpreadEntry : IdEntry {
    static uint64_t hash(uint64_t k) { return (k * 0x9E3779B97F4A7C15ull) >> 40; }
};

template <class E> struct Hashed {
    SteadyCore<E> core;
    HeapTables heap;
    uint32_t find(uint64_t k) const {
        const E* e = core.entry(k);
        return e ? e->slot : 0;
    }
    void insert(uint64_t k, uint32_t v) { core.insert(SteadyHeap<E>{heap}, k, v); }
    void erase(uint64_t k) { core.erase(SteadyHeap<E>{heap}, k); }
    ~Hashed() { core.clear(SteadyHeap<E>{heap}); }
};

// The same table with an address in its entries, and the key's own bucket looked at first: nearly every key stands there.
struct AddressEntry {
    using Key = uint64_t;
    static constexpr bool kPlain = true;
    uint64_t key;
    void* at;
    static bool empty(const AddressEntry& e) { return !e.key; }
    static bool full(const AddressEntry& e) { return e.at; }
    static uint64_t key_of(const AddressEntry& e) { return e.key; }
    static uint64_t hash(uint64_t k) { return (k * 0x9E3779B97F4A7C15ull) >> 40; }
    void make(uint64_t k, void* p) {
        key = k;
        at = p;
    }
    static void transfer(AddressEntry& to, const AddressEntry& from) { to = from; }
    static void bury(AddressEntry& e) { e.at = nullptr; }
    static void destroy(AddressEntry& e) { e = {}; }
    static void shift(AddressEntry& to, AddressEntry& from) {
        to = from;
        from = {};
    }
};

template <class T> struct Lean {
    SteadyCore<AddressEntry> core;
    HeapTables heap;
    // An entry for a key no id has, so the table is always there.
    Lean() { insert(~uint64_t(0), reinterpret_cast<T*>(this)); }
    T* find(uint64_t k) const {
        const AddressEntry& e = core.tab[AddressEntry::hash(k) & (core.cap - 1)];
        return static_cast<T*>(DV_LIKELY(e.key == k) ? e.at : search(k));
    }
    [[gnu::noinline]] void* search(uint64_t k) const {
        const AddressEntry* e = core.entry(k);
        return e ? e->at : nullptr;
    }
    void insert(uint64_t k, T* p) { core.insert(SteadyHeap<AddressEntry>{heap}, k, static_cast<void*>(p)); }
    void erase(uint64_t k) { core.erase(SteadyHeap<AddressEntry>{heap}, k); }
    ~Lean() { core.clear(SteadyHeap<AddressEntry>{heap}); }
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
    Hashed<IdEntry> index;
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
template <uint32_t Run, class Place, class Entry = IdEntry> struct Runs {
    static std::string name() { return "an entry per " + std::to_string(Run) + " ids, " + std::to_string(sizeof(Place)) + " B each" + (std::is_same_v<Entry, IdEntry> ? "" : ", spread"); }
    PagePool pool;
    Hashed<Entry> index;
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
    Place place(Id id) const {
        uint32_t r = index.find(key(id));
        return r ? places[r * Run | uint32_t(id.v & (Run - 1))] : Place{};
    }
    Loc loc(Id id) const {
        if constexpr (sizeof(Place) == 4) return blocks.loc(place(id));
        else return place(id);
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

// No hash and no slot: a device's counter picks a page of places through two levels of addresses, as a processor finds memory.
// What is missing leads to a page of zeros, so a read never asks. Pages and middle levels with nothing alive go.
template <uint32_t PageBits> struct Directory {
    static constexpr uint32_t kIds = 1u << PageBits, kMidBits = 10, kMid = 1u << kMidBits;
    static std::string name() { return "a directory over the counter, pages of " + std::to_string(kIds) + ", 4 B each"; }
    struct Page {
        uint32_t place[kIds];
    };
    struct Mid {
        Page* at[kMid];
        uint32_t live[kMid];
        uint32_t used;
    };
    struct Device {
        std::vector<Mid*> mids;
        uint64_t ids = 0;
    };
    inline static Page no_page{};
    Mid no_mid{};
    PagePool pool;
    std::vector<Device> devices;
    std::vector<Page*> spare;
    size_t pages = 0, middles = 0;
    Blocks blocks;
    Directory() { std::fill(no_mid.at, no_mid.at + kMid, &no_page); }
    uint32_t place(Id id) const {
        if (id.device() >= devices.size()) return 0;
        const Device& d = devices[id.device()];
        uint64_t c = id.counter();
        if (c >= d.ids) return 0;
        return d.mids[c >> (PageBits + kMidBits)]->at[c >> PageBits & (kMid - 1)]->place[c & (kIds - 1)];
    }
    Loc loc(Id id) const { return blocks.loc(place(id)); }
    Page* take() {
        if (spare.empty()) {
            auto* p = reinterpret_cast<Page*>(pool.take());
            for (size_t i = 0; i < kPageBytes / sizeof(Page); ++i) spare.push_back(p + i);
        }
        Page* p = spare.back();
        spare.pop_back();
        ++pages;
        return p;
    }
    void add(Id id, Loc l) {
        if (id.device() >= devices.size()) devices.resize(id.device() + 1);
        Device& d = devices[id.device()];
        uint64_t c = id.counter();
        while (c >= d.ids) {
            d.mids.push_back(&no_mid);
            d.ids += uint64_t(kMid) << PageBits;
        }
        Mid*& m = d.mids[c >> (PageBits + kMidBits)];
        if (m == &no_mid) {
            m = new Mid(no_mid);
            ++middles;
        }
        uint32_t at = c >> PageBits & (kMid - 1);
        if (!m->live[at]++) {
            m->at[at] = take();
            ++m->used;
        }
        m->at[at]->place[c & (kIds - 1)] = blocks.place(l);
    }
    void remove(Id id) {
        Device& d = devices[id.device()];
        uint64_t c = id.counter();
        Mid*& m = d.mids[c >> (PageBits + kMidBits)];
        uint32_t at = c >> PageBits & (kMid - 1);
        m->at[at]->place[c & (kIds - 1)] = 0;
        if (--m->live[at]) return;
        spare.push_back(m->at[at]);
        --pages;
        m->at[at] = &no_page;
        if (--m->used) return;
        delete m;
        --middles;
        m = &no_mid;
    }
    size_t bytes() const { return pages * sizeof(Page) + middles * sizeof(Mid) + blocks.all.size() * 12; }
    ~Directory() {
        for (Device& d : devices)
            for (Mid* m : d.mids)
                if (m != &no_mid) delete m;
    }
};

// A run's 256 places and its number, from pages of 16 KB.
struct RunPages {
    PagePool pool;
    Paged<uint32_t> places{pool};
    std::vector<uint32_t> live{0}, spare;
    uint32_t take() {
        if (spare.empty()) {
            live.push_back(0);
            places.ensure(uint32_t(live.size()) * 256 - 1);
            return uint32_t(live.size() - 1);
        }
        uint32_t r = spare.back();
        spare.pop_back();
        return r;
    }
    uint32_t* at(uint32_t r) { return &places[r * 256]; }
    size_t bytes() const { return pool.used + live.size() * 12; }
};

// As the directory, but its middle level holds few runs and is found by hash, so scattered ids cost little.
template <uint32_t MidBits> struct Chunks {
    static constexpr uint32_t kRuns = 1u << MidBits;
    static std::string name() { return "groups of " + std::to_string(kRuns) + " runs of 256, found by a lean hash"; }
    struct Mid {
        uint32_t* at[kRuns];
        uint32_t run[kRuns];
        uint32_t used;
    };
    inline static uint32_t no_places[256]{};
    RunPages runs;
    Lean<Mid> index;
    size_t mids = 0;
    Blocks blocks;
    static uint64_t key(Id id) { return (id.v >> (8 + MidBits)) + 1; }
    static uint32_t run_in(Id id) { return id.v >> 8 & (kRuns - 1); }
    uint32_t place(Id id) const {
        const Mid* m = index.find(key(id));
        return m ? m->at[run_in(id)][id.v & 255] : 0;
    }
    Loc loc(Id id) const { return blocks.loc(place(id)); }
    void add(Id id, Loc l) {
        Mid* m = index.find(key(id));
        if (!m) {
            m = new Mid{};
            std::fill(m->at, m->at + kRuns, &no_places[0]);
            index.insert(key(id), m);
            ++mids;
        }
        uint32_t i = run_in(id);
        if (!m->run[i]) {
            m->run[i] = runs.take();
            m->at[i] = runs.at(m->run[i]);
            ++m->used;
        }
        ++runs.live[m->run[i]];
        m->at[i][id.v & 255] = blocks.place(l);
    }
    void remove(Id id) {
        Mid* m = index.find(key(id));
        uint32_t i = run_in(id);
        m->at[i][id.v & 255] = 0;
        if (--runs.live[m->run[i]]) return;
        runs.spare.push_back(m->run[i]);
        m->run[i] = 0;
        m->at[i] = no_places;
        if (--m->used) return;
        index.erase(key(id));
        delete m;
        --mids;
    }
    size_t bytes() const { return runs.bytes() + mids * sizeof(Mid) + index.core.bytes() + blocks.all.size() * 12; }
};

struct Value {
    float x, y, z, rot, sx, sy;
};

// A column keeps its address for each block of rows, so a value is found without its table.
template <class C> struct ByBlock : C {
    static std::string name() { return C::name() + ", address by block"; }
    const Value* rows = nullptr;
    std::vector<const Value*> base{nullptr};
    const Value* value(Id id) const {
        uint32_t p = C::place(id);
        const Value* b = base[p >> Blocks::kBits];
        return b ? b + (p & (Blocks::kRows - 1)) : nullptr;
    }
    void add(Id id, Loc l) {
        C::add(id, l);
        while (base.size() < this->blocks.all.size()) base.push_back(rows + this->blocks.all[base.size()].row);
    }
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

float g_sink = 0;

double p50(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct Times {
    double read = 1e9, few = 1e9, churn = 1e9, bytes = 0;
};

template <class C> const Value* value_of(const C& c, Id id, std::byte* const* bases) {
    if constexpr (requires { c.value(id); }) {
        return c.value(id);
    } else {
        Loc l = c.loc(id);
        auto* b = reinterpret_cast<const Value*>(bases[l.table]);
        return b ? b + l.row : nullptr;
    }
}

template <class C> void time_it(uint32_t n, Times& best) {
    C c;
    std::vector<Value> rows(size_t(n) + 20000);
    for (size_t i = 0; i < rows.size(); ++i) rows[i].x = float(i % 7);
    std::byte* bases[4] = {nullptr, reinterpret_cast<std::byte*>(rows.data()), nullptr, nullptr};
    if constexpr (requires { c.rows; }) c.rows = rows.data();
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
            for (Id id : of)
                if (const Value* v = value_of(c, id, bases)) s += v->x;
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
    best = {std::min(best.read, p50(read) / 100), std::min(best.few, p50(few) / 7), std::min(best.churn, p50(churn) / 10), double(c.bytes()) / n};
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
    std::vector<Times> best(sizeof...(C));
    for (int round = 0; round < 3; ++round) {
        size_t i = 0;
        (time_it<C>(n, best[i++]), ...);
    }
    std::printf("| Way | read 100k at random, ns each | read 7k at random, ns each | add and delete, ns each pair | bytes per id |\n|---|---|---|---|---|\n");
    size_t i = 0;
    ((std::printf("| %s | %.2f | %.2f | %.1f | %.1f |\n", C::name().c_str(), best[i].read, best[i].few, best[i].churn, best[i].bytes), ++i), ...);
}

template <class... C> void memory() {
    std::printf("\nBytes per live id when one id in so many stays, 200k staying (20k for 1 in 1000):\n\n| Way | 1 in 1 | 1 in 9 (ink) | 1 in 100 | 1 in 1000 |\n|---|---|---|---|---|\n");
    (std::printf("| %s | %.0f | %.0f | %.0f | %.0f |\n", C::name().c_str(), bytes_after<C>(200000, 1), bytes_after<C>(200000, 9), bytes_after<C>(200000, 100), bytes_after<C>(20000, 1000)), ...);
}

} // namespace

int main(int argc, char** argv) {
    uint32_t n = argc > 1 ? uint32_t(std::atoi(argv[1])) : 1000000;
    std::printf("%u ids\n\n", n);
    all<Runs<64, uint32_t, SpreadEntry>, ByBlock<Directory<8>>, ByBlock<Chunks<4>>, ByBlock<Chunks<5>>, ByBlock<Chunks<6>>, Records12, Sparse8>(n);
    memory<Runs<64, uint32_t, SpreadEntry>, Directory<8>, Chunks<4>, Chunks<5>, Chunks<6>>();
    return g_sink == 12345.f;
}
