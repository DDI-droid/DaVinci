#include <doctest/doctest.h>

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <random>
#include <set>
#include <vector>

#include "davinci/framework.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

// Pages of [p, p + n) the system holds in memory.
size_t resident_pages(const void* p, size_t n) {
    size_t ps = Arena::page_bytes();
    uintptr_t a = uintptr_t(p) & ~(ps - 1), e = align_up(uintptr_t(p) + n, ps);
#if defined(__APPLE__)
    std::vector<char> v((e - a) / ps);
#else
    std::vector<unsigned char> v((e - a) / ps);
#endif
    REQUIRE(mincore(reinterpret_cast<char*>(a), e - a, v.data()) == 0);
    size_t r = 0;
    for (auto c : v) r += c & 1;
    return r;
}

// Apple's reusable pages stay resident until the system wants them, so only Linux shows them gone at once.
constexpr bool kGoneAtOnce =
#if defined(__linux__)
    true;
#else
    false;
#endif

void idle(World& w, uint64_t steps = Store::kIdleSteps + 16) {
    for (uint64_t i = 0; i < steps; ++i) w.step();
}

Pool& pool_of(World& w, TypeId t) { return w.store().pools[size_t(w.store().meta[t].pool)]; }

Column& column_of(World& w, Id e, TypeId t) {
    Store& s = w.store();
    const Loc* l = s.loc(e);
    return s.tables[l->table].cols[s.col_index[size_t(l->table) * s.stride + t]];
}

} // namespace

TEST_CASE("memory: the lowest-first set agrees with an ordered set") {
    Arena* a = Arena::create_private(size_t(1) << 30);
    LowBits bits;
    std::set<uint64_t> ref;
    std::mt19937_64 rng(3);
    for (int round = 0; round < 200000; ++round) {
        if (ref.empty() || rng() % 3) {
            uint64_t v = rng() % 2 ? rng() % 5000 : rng() % (uint64_t(1) << 24);
            if (ref.insert(v).second) bits.insert(a, v);
        } else {
            auto it = ref.lower_bound(rng() % (uint64_t(1) << 24));
            if (it == ref.end()) it = ref.begin();
            bits.erase(*it);
            ref.erase(it);
        }
        REQUIRE(bits.lowest() == (ref.empty() ? LowBits::kNone : *ref.begin()));
    }
    for (uint64_t v : ref) CHECK(bits.contains(v));
    CHECK(!bits.contains(uint64_t(1) << 30));
    Arena::destroy(a);
}

TEST_CASE("memory: new elements take the lowest free slots, so live elements pack low") {
    auto w = test_world(0);
    Store& s = w->store();
    std::set<uint32_t> free;
    for (uint32_t i = 1; i < s.next_slot; ++i)
        if (s.free_slots.contains(i)) free.insert(i);
    auto create = [&] {
        uint32_t expect = free.empty() ? s.next_slot : *free.begin();
        Id e = w->create();
        CHECK(s.handle(e).slot == expect);
        free.erase(expect);
        return e;
    };
    std::vector<Id> ids;
    for (int i = 0; i < 20000; ++i) ids.push_back(create());
    std::shuffle(ids.begin(), ids.end(), std::mt19937(11));
    for (int i = 0; i < 10000; ++i) {
        free.insert(s.handle(ids[size_t(i)]).slot);
        w->destroy(ids[size_t(i)]);
    }
    uint32_t top = s.next_slot;
    for (int i = 0; i < 12000; ++i) create();
    CHECK(s.next_slot == top + 2000);
    CHECK(free.empty());
}

TEST_CASE("memory: a board cleared after a peak gives back its records, memberships and column tails, and grows again in the same place") {
    auto w = test_world(0);
    Store& s = w->store();
    TypeId big = w->type<t::Big>(), sel = w->type<t::Selected>();
    constexpr int kN = 100000;
    auto grow = [&] {
        std::vector<Id> ids;
        for (int i = 0; i < kN; ++i) {
            Id e = w->create();
            t::Big b{};
            b.m[0] = float(i);
            b.m[63] = float(-i);
            w->set(e, b);
            if (i % 2) w->set(e, t::Selected{uint32_t(i)});
            ids.push_back(e);
        }
        w->step();
        return ids;
    };
    std::vector<Id> ids = grow();
    std::vector<std::byte*> records, members;
    for (const PageGroup& g : s.pages.groups) records.push_back(g.base);
    for (const PageGroup& g : pool_of(*w, sel).member.groups) members.push_back(g.base);
    std::byte* col = column_of(*w, ids[0], big).data;
    size_t col_bytes = size_t(kN) * sizeof(t::Big), heap = s.arena->heap_size(), ranges = s.arena->range_bytes();
    REQUIRE(column_of(*w, ids[0], big).reserved > 0);
    CHECK(resident_pages(col, col_bytes) > 0);

    for (Id e : ids) w->destroy(e);
    idle(*w);
    for (RecPage* p : s.pages.at) CHECK(!p);
    for (const PageGroup& g : s.pages.groups) CHECK(g.given_back == 1);
    for (MemberPage* m : pool_of(*w, sel).member.at) CHECK(!m);
    CHECK(s.index.dropped.n == 0);
    CHECK(s.index.bytes() <= IdSlots::kMinCap * 2 * sizeof(IdSlots::Entry));
    if (kGoneAtOnce) {
        for (const PageGroup& g : s.pages.groups) CHECK(resident_pages(g.base, RecPages::kGroupBytes) == 0);
        for (const PageGroup& g : pool_of(*w, sel).member.groups)
            if (g.base) CHECK(resident_pages(g.base, sizeof(MemberPage)) == 0);
        CHECK(resident_pages(col, col_bytes) == 0);
    }

    ids = grow();
    REQUIRE(s.pages.groups.n == records.size());
    for (size_t i = 0; i < records.size(); ++i) CHECK(s.pages.groups[i].base == records[i]);
    for (size_t i = 0; i < members.size(); ++i) CHECK(pool_of(*w, sel).member.groups[i].base == members[i]);
    CHECK(column_of(*w, ids[0], big).data == col);
    CHECK(s.arena->range_bytes() <= ranges);
    CHECK(s.arena->heap_size() <= heap + (size_t(1) << 20));
    for (int i = 0; i < kN; ++i) {
        REQUIRE(w->get<t::Big>(ids[size_t(i)])->m[63] == float(-i));
        if (i % 2) REQUIRE(w->get<t::Selected>(ids[size_t(i)])->by == uint32_t(i));
    }
}

TEST_CASE("memory: a handle into pages that went back misses without touching them, and the slot serves again once reused") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    TypeId pos = w->type<t::Pos>();
    constexpr uint32_t kGroupSlots = RecPages::kGroup * kPageSlots;
    std::vector<Handle> hs;
    for (uint32_t i = 1; i < 2 * kGroupSlots + 1000; ++i) {
        Id e = w->create();
        w->set(e, t::Pos{float(i), 0});
        hs.push_back(s.handle(e));
    }
    for (const Handle& h : hs)
        if (h.slot >= kGroupSlots) w->destroy(h.id);
    idle(*w);
    CHECK(!s.pages.groups[0].given_back);
    CHECK(s.pages.groups[1].given_back);
    CHECK(s.pages.groups[2].given_back);
    for (const Handle& h : hs) {
        if (h.slot < kGroupSlots) {
            REQUIRE(s.slot_of(h) == h.slot);
            REQUIRE(w->get<t::Pos>(h.id)->x == float(h.slot));
            continue;
        }
        REQUIRE(!s.alive(h));
        REQUIRE(!s.get(h, pos));
        REQUIRE(!s.loc(h));
    }
    for (uint32_t pg = RecPages::kGroup; pg < s.pages.at.n; ++pg) CHECK(!s.pages.at[pg]);
    if (kGoneAtOnce)
        for (uint32_t g : {1u, 2u}) CHECK(resident_pages(s.pages.groups[g].base, RecPages::kGroupBytes) == 0);

    Handle stale = hs[kGroupSlots - 1];
    REQUIRE(stale.slot == kGroupSlots);
    Id fresh = w->create();
    Handle h = s.handle(fresh);
    CHECK(h.slot == kGroupSlots);
    CHECK(!s.pages.groups[1].given_back);
    CHECK(s.pages.groups[2].given_back);
    CHECK(!s.alive(stale));
    CHECK(s.alive(h));
    w->set(fresh, t::Pos{7, 7});
    CHECK(w->get<t::Pos>(h)->x == 7);
}

TEST_CASE("memory: pages that empty and fill again within the idle steps stay, and a long clear goes back a budget at a time") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    constexpr uint32_t kGroupSlots = RecPages::kGroup * kPageSlots;
    std::vector<Id> low, high;
    for (uint32_t i = 1; i < kGroupSlots + 5000; ++i) (i < kGroupSlots ? low : high).push_back(w->create());
    for (Id e : high) w->destroy(e);
    idle(*w, Store::kIdleSteps - 10);
    for (Id& e : high) e = w->create();
    idle(*w, 20);
    CHECK(!s.pages.groups[1].given_back);
    CHECK(s.pages.at[RecPages::kGroup]);

    constexpr int kBig = 100000;
    static_assert(kBig * sizeof(t::Big) > Store::kGiveBackBytes);
    for (int i = 0; i < kBig; ++i) {
        Id e = w->create();
        w->set(e, t::Big{});
        high.push_back(e);
    }
    w->step();
    TypeId big = w->type<t::Big>();
    std::byte* col = column_of(*w, high.back(), big).data;
    const Tail& tail = s.tables[s.table_for(&big, 1)].tail;
    for (Id e : high) w->destroy(e);
    idle(*w, Store::kIdleSteps + 1);
    CHECK(tail.high > 0);
    idle(*w, 16);
    CHECK(tail.high == 0);
    if (kGoneAtOnce) CHECK(resident_pages(col, size_t(kBig) * sizeof(t::Big)) == 0);
    CHECK(s.pages.groups[1].given_back);
    CHECK(!s.pages.groups[0].given_back);
    for (Id e : low) CHECK(w->alive(e));
}

#if defined(__linux__)
TEST_CASE("memory: on a shared arena the pages that go back are freed for every process that maps it") {
    void* addr = reinterpret_cast<void*>(uintptr_t(0x7c0000000000));
    int fd = -1;
    Arena* a = Arena::create_shared(size_t(1) << 30, addr, &fd);
    Store* store = Store::create(a, 0);
    {
        World w(store);
        std::vector<Id> ids;
        for (int i = 0; i < 70000; ++i) {
            Id e = w.create();
            w.set(e, t::Selected{uint32_t(i)});
            ids.push_back(e);
        }
        w.step();
        std::byte* base = store->pages.groups[0].base;
        CHECK(resident_pages(base, RecPages::kGroupBytes) > 0);
        for (Id e : ids) w.destroy(e);
        idle(w);
        CHECK(store->pages.groups[0].given_back);
        CHECK(resident_pages(base, RecPages::kGroupBytes) == 0);
        for (const PageGroup& g : pool_of(w, w.type<t::Selected>()).member.groups) CHECK(resident_pages(g.base, sizeof(MemberPage)) == 0);
        Id e = w.create();
        CHECK(store->handle(e).slot == 1);
        CHECK(w.alive(e));
    }
    Arena::destroy(a);
    close(fd);
}
#endif
