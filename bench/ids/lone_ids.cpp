// What entities hold when few of the ids around them stay, in either layout of the store: built once per commit, see store-1.yml.
#include <sys/mman.h>

#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include "davinci/arena.hpp"
#include "davinci/store.hpp"

using namespace dv;

namespace {

struct Held {
    size_t heap = 0, places = 0, members = 0, arrays = 0, ids = 0, resident = 0;
    size_t total() const { return heap + places + members + arrays + ids; }
};

size_t resident_in(const Arena* a) {
    const size_t ps = Arena::page_bytes(), n = a->reserved() / ps;
#if defined(__APPLE__)
    std::vector<char> v(n);
#else
    std::vector<unsigned char> v(n);
#endif
    if (mincore(reinterpret_cast<char*>(const_cast<Arena*>(a)), a->reserved(), v.data()) != 0) return 0;
    size_t r = 0;
    for (auto c : v) r += c & 1;
    return r * ps;
}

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
    h.resident = resident_in(s.arena);
    return h;
}

struct Board {
    Arena* arena = Arena::create_private(size_t(8) << 30);
    Store* s = Store::create(arena, 0);
    TypeId pos = type("probe.Pos", 8, Storage::Table), sel = type("probe.Selected", 4, Storage::Sparse);
    uint32_t table = s->table_for(&pos, 1);
    Held before = held(*s);
    size_t live = 0;

    ~Board() { Arena::destroy(arena); }
    TypeId type(const char* name, uint32_t size, Storage st) {
        TypeDesc d;
        d.name = name;
        d.size = size;
        d.align = 4;
        d.storage = st;
        d.fields.push_back({"bytes", 0, size, 1, Scalar::Bytes});
        return s->register_type(d);
    }
    void make(Id id, bool sparse, Id parent = {}) {
        s->create_in_with_id(id, table, parent);
        uint32_t v = 1;
        if (sparse) s->add(id, sel, &v);
        ++live;
    }
    void gone(Id id) {
        s->destroy(id);
        --live;
    }
    void step() {
        s->drain_log([](const StructOp&) {});
        s->drain_changes([](Id, TypeId, const void*) {});
        ++s->step;
        s->give_back();
    }
    void report(const char* what) {
        for (int i = 0; i < 900; ++i) step();
        Held h = held(*s);
        const double n = double(live);
        std::printf("%-68s %8zu | %10.1f %10.1f %10.1f %10.1f %10.1f | %10.1f | %10.1f | %8.2f\n", what, live, double(h.heap - before.heap) / n,
                    double(h.places) / n, double(h.members) / n, double(h.arrays) / n, double(h.ids) / n, double(h.total() - before.heap) / n,
                    double(h.resident - before.resident) / n, double(h.total() - before.heap) / 1e6);
    }
};

// The ids of store_test.cpp's "records: scattered ids from many devices": 2,000, each far from the next.
void scattered(bool sparse) {
    Board b;
    std::vector<Id> ids;
    for (uint16_t d = 1; d <= 40; ++d)
        for (uint64_t k = 1; k <= 50; ++k) ids.push_back(Id(d, k * 1000003ull * d));
    for (Id id : ids) b.make(id, sparse, id == ids[0] ? Id{} : ids[0]);
    b.report(sparse ? "2,000 ids far apart, one sparse component each" : "2,000 ids far apart");
}

// Ids made in order while the board steps until `n` stay; 1 in `keep` stays and the others go a step later.
void churn(size_t n, uint64_t keep, bool sparse) {
    Board b;
    std::vector<Id> last, now;
    size_t stay = 0;
    for (uint64_t k = 1; stay < n;) {
        for (int i = 0; i < 1000 && stay < n; ++i, ++k) {
            const bool stays = k % keep == 0;
            b.make(Id(0, k), sparse && stays);
            if (stays) ++stay;
            else now.push_back(Id(0, k));
        }
        for (Id id : last) b.gone(id);
        last.swap(now);
        now.clear();
        b.step();
    }
    for (Id id : last) b.gone(id);
    char what[80];
    std::snprintf(what, sizeof(what), "%zu made while stepping, 1 in %llu stays%s", n, (unsigned long long)keep, sparse ? ", one sparse component" : "");
    b.report(what);
}

// A million at once, then all but 1 in `keep` go; 0 leaves a single one.
void peak(uint64_t keep, bool sparse) {
    Board b;
    constexpr uint64_t kN = 1000000;
    for (uint64_t k = 1; k <= kN; ++k) b.make(Id(0, k), sparse);
    b.step();
    for (uint64_t k = 1; k <= kN; ++k)
        if (keep ? k % keep != 0 : k != kN / 2) b.gone(Id(0, k));
    char what[80];
    if (keep) std::snprintf(what, sizeof(what), "after a peak of 1M, 1 in %llu left%s", (unsigned long long)keep, sparse ? ", one sparse component" : "");
    else std::snprintf(what, sizeof(what), "after a peak of 1M, a single one left%s", sparse ? ", one sparse component" : "");
    b.report(what);
}

} // namespace

// With --ink, only what ink leaves, at more sizes.
int main(int argc, char**) {
    setenv("DV_NO_HUGEPAGES", "1", 1);
    std::printf("page %zu, places page %zu, membership page %zu\n", Arena::page_bytes(), sizeof(**std::declval<Store&>().pages.at.data), sizeof(MemberPage));
    std::printf("%-68s %8s | %10s %10s %10s %10s %10s | %10s | %10s | %8s\n", "bytes per entity", "entities", "heap", "places", "members", "arrays", "id table", "total",
                "resident", "total MB");
    if (argc > 1) {
        for (bool sparse : {false, true})
            for (size_t n = 100000; n <= 1200000; n += 100000) churn(n, 9, sparse);
        return 0;
    }
    for (bool sparse : {false, true}) {
        scattered(sparse);
        for (size_t n : {10000, 100000})
            for (uint64_t keep : {1, 9, 100, 1000}) churn(n, keep, sparse);
        for (uint64_t keep : {1, 9}) churn(1000000, keep, sparse);
        for (uint64_t keep : {9, 100, 1000, 10000, 0}) peak(keep, sparse);
    }
    return 0;
}
