// Where the time of a read by id goes: the calls the library has, the same path with everything it needs held in registers,
// shorter paths, and what the memory alone takes.
#include <cstdio>
#include <functional>

#include <sys/mman.h>

#include "store_adapter.hpp"

using namespace dv;

namespace {

template <class T> T* pages(size_t n) {
    size_t bytes = align_up(n * sizeof(T) + 1, Arena::kHuge);
    void* p = std::aligned_alloc(Arena::kHuge, bytes);
#if defined(__linux__)
    madvise(p, bytes, MADV_HUGEPAGE);
#endif
    std::memset(p, 0, bytes);
    return static_cast<T*>(p);
}

// One table: a run of ids and its places side by side.
template <uint32_t Bits> struct FlatRuns {
    static constexpr uint32_t kIds = 1u << Bits;
    struct Entry {
        uint64_t key;
        const uint32_t* places;
    };
    Entry* tab;
    uint64_t mask;
    static DV_INLINE uint64_t key(Id id) { return id.v | (kIds - 1); }
    static DV_INLINE uint64_t hash(uint64_t k) { return (k >> Bits) * 0x9E3779B97F4A7C15ull >> 32; }
    FlatRuns(const Store& s, uint32_t n) {
        uint32_t runs = (n >> Bits) + 1, cap = 4;
        while (cap < runs * 2) cap *= 2;
        tab = pages<Entry>(cap);
        mask = cap - 1;
        uint32_t* places = pages<uint32_t>(size_t(runs) * kIds);
        for (uint32_t i = 1; i <= n; ++i) places[i] = s.place_of(Id(0, i));
        for (uint32_t r = 0; r < runs; ++r) {
            uint64_t k = key(Id(0, uint64_t(r) << Bits)), at = hash(k) & mask;
            while (tab[at].key) at = (at + 1) & mask;
            tab[at] = {k, places + (size_t(r) << Bits)};
        }
    }
    DV_INLINE uint32_t place(Id id) const {
        uint64_t k = key(id), at = hash(k) & mask;
        while (DV_UNLIKELY(tab[at].key != k)) at = (at + 1) & mask;
        return tab[at].places[id.v & (kIds - 1)];
    }
};

float no_value[16];

struct Bench {
    V1Store& v;
    uint32_t n;
    std::vector<uint32_t> ids;
    std::vector<std::pair<std::string, std::vector<double>>> times;
    size_t turn = 0;

    template <class F> void time(const char* name, F&& f) {
        if (turn == times.size()) times.push_back({name, {}});
        Timer t;
        g_sink = f();
        times[turn++].second.push_back(t.us() * 1000 / double(ids.size()));
    }
    template <class P> DV_NOINLINE float through(P place) const {
        std::byte* const* values = v.s->by_type.data[v.cT].values;
        float sum = 0;
        for (uint32_t i : ids) {
            uint32_t p = place(V1Store::id(i));
            const std::byte* b = values[p >> kBlockShift];
            sum += *reinterpret_cast<const float*>(b ? b + size_t(p & kRowMask) * sizeof(Transform) : reinterpret_cast<const std::byte*>(no_value));
        }
        return sum;
    }
};

} // namespace

int main(int argc, char** argv) {
    const uint32_t n = argc > 1 ? uint32_t(std::atoi(argv[1])) : 1000000;
    Config cfg;
    cfg.n = n;
    Board board = makeBoard(n, cfg.groups, false);
    V1Store v(cfg);
    v.build(board);
    Store& s = *v.s;
    Bench b{v, n, {}, {}};
    Rng rng(5);
    b.ids.resize(100000);
    std::vector<const Transform*> value_of(n);
    for (uint32_t i = 0; i < n; ++i) value_of[i] = v.at<Transform>(V1Store::id(i), v.cT);
    FlatRuns<8> flat8(s, n);
    std::vector<uint32_t> places(n), copy(n + 1 + kRunSlots);
    for (uint32_t i = 0; i < n; ++i) places[i] = copy[i + 1] = s.place_of(V1Store::id(i));
    std::vector<const IdSpan*> span_at;
    std::vector<const uint32_t*> run_at, copy_at;
    uint32_t moved = 0, apart = 0;
    for (uint64_t v = 0; v <= n; v += kRunSlots) {
        const Id id(0, v);
        const IdSpan& span = s.spans.find(IdSpan::key(id));
        if (v % (kRunSlots * IdSpan::kRuns) == 0) {
            span_at.push_back(&span);
            const IdEntry& own = s.spans.tab[IdEntry::hash(IdSpan::key(id)) & (s.spans.cap - 1)];
            moved += own.key != IdSpan::key(id);
        }
        run_at.push_back(span.places[IdSpan::run_in(id)]);
        copy_at.push_back(copy.data() + v);
        apart += run_at.size() > 1 && run_at.back() != run_at[run_at.size() - 2] + kRunSlots;
    }
    std::printf("\n%zu spans in %llu buckets, %u not in their own; %zu runs, %u not behind the one before; a span takes %zu bytes\n", span_at.size(),
                (unsigned long long)s.spans.cap, moved, run_at.size(), apart, sizeof(IdSpan));
    std::vector<const Transform*> value_at(b.ids.size());
    for (int round = 0; round < 40; ++round) {
        for (uint32_t& i : b.ids) i = rng.below(n);
        for (size_t i = 0; i < b.ids.size(); ++i) value_at[i] = value_of[b.ids[i]];
        b.turn = 0;
        // Everything is streamed first, as the frame's passes over the columns do, so each variant finds the caches alike.
        auto next = [&] { v.passAll(); };
        next();
        b.time("Store::get, its type number kept by the caller (the old call)", [&] {
            float sum = 0;
            for (uint32_t i : b.ids) sum += v.at<Transform>(V1Store::id(i), v.cT)->x;
            return sum;
        });
        next();
        b.time("World::get<T> (the new call)", [&] {
            float sum = 0;
            for (uint32_t i : b.ids) sum += v.world->get<Transform>(V1Store::id(i))->x;
            return sum;
        });
        next();
        b.time("the store's path, nothing loaded twice", [&] {
            const IdEntry* tab = s.spans.tab;
            const uint64_t mask = s.spans.cap - 1;
            return b.through([=](Id id) {
                uint64_t key = IdSpan::key(id), at = IdEntry::hash(key) & mask;
                while (DV_UNLIKELY(tab[at].key != key)) at = (at + 1) & mask;
                return tab[at].span->places[IdSpan::run_in(id)][id.v & kRunMask];
            });
        });
        next();
        b.time("one table, 256 ids an entry", [&] { return b.through([=](Id id) { return flat8.place(id); }); });
        next();
        b.time("the place alone, by the store's path", [&] {
            uint32_t sum = 0;
            for (uint32_t i : b.ids) sum += s.place_of(V1Store::id(i));
            return float(sum);
        });
        next();
        b.time("- without the check of the key", [&] {
            const IdEntry* tab = s.spans.tab;
            const uint64_t mask = s.spans.cap - 1;
            uint32_t sum = 0;
            for (uint32_t i : b.ids) {
                const Id id = V1Store::id(i);
                sum += tab[IdEntry::hash(IdSpan::key(id)) & mask].span->places[IdSpan::run_in(id)][id.v & kRunMask];
            }
            return float(sum);
        });
        next();
        b.time("- the span from an array instead of the hash", [&] {
            uint32_t sum = 0;
            for (uint32_t i : b.ids) {
                const Id id = V1Store::id(i);
                sum += span_at[id.v >> (kRunBits + IdSpan::kBits)]->places[IdSpan::run_in(id)][id.v & kRunMask];
            }
            return float(sum);
        });
        next();
        b.time("- the run from an array instead of hash and span", [&] {
            uint32_t sum = 0;
            for (uint32_t i : b.ids) {
                const Id id = V1Store::id(i);
                sum += run_at[id.v >> kRunBits][id.v & kRunMask];
            }
            return float(sum);
        });
        next();
        b.time("- the same, the runs' places copied to one array", [&] {
            uint32_t sum = 0;
            for (uint32_t i : b.ids) {
                const Id id = V1Store::id(i);
                sum += copy_at[id.v >> kRunBits][id.v & kRunMask];
            }
            return float(sum);
        });
        next();
        b.time("the place alone, from one array", [&] {
            uint32_t sum = 0;
            for (uint32_t i : b.ids) sum += places[i];
            return float(sum);
        });
        next();
        b.time("the place from one array, the value by its block", [&] { return b.through([p = places.data()](Id id) { return p[V1Store::idx(id)]; }); });
        next();
        b.time("an address for each id", [&] {
            float sum = 0;
            for (uint32_t i : b.ids) sum += value_of[i]->x;
            return sum;
        });
        next();
        b.time("the addresses in order of reading: the value's memory alone", [&] {
            float sum = 0;
            for (const Transform* t : value_at) sum += t->x;
            return sum;
        });
    }
    std::printf("\n| %u elements, ns per read | Median | Best |\n|---|---|---|\n", n);
    for (auto& [name, t] : b.times) {
        std::sort(t.begin(), t.end());
        std::printf("| %s | %.2f | %.2f |\n", name.c_str(), t[t.size() / 2], t[0]);
    }
#if defined(__linux__)
    std::fflush(stdout);
    if (std::system("grep -E 'Rss|AnonHuge' /proc/$PPID/smaps_rollup")) std::puts("no smaps_rollup");
#endif
}
