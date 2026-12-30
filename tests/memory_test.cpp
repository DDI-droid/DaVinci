// Memory after a peak: lowest-first runs of slots, and pages that held nothing for the idle steps going back within the budget.
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <vector>

#include <doctest/doctest.h>

#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

// Ids a run apart that fill an id table of 2 MB, the least that stands in a range and goes back in huge pages.
constexpr int kLargeTableIds = 17000;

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

// Enough steps for everything waiting to have waited and gone back, at the step's budget.
uint64_t settle_steps(size_t bytes) { return Store::kIdleSteps + bytes / Store::kGiveBackBytes + 8; }

void steps(World& w, uint64_t n) {
    for (uint64_t i = 0; i < n; ++i) w.step();
}

Pool& pool_of(World& w, TypeId t) { return w.store().pools[size_t(w.store().meta[t].pool)]; }

Table& table_of(World& w, Id e) { return w.store().tables[w.store().loc(e)->table]; }

Column& column_of(World& w, Id e, TypeId t) {
    Store& s = w.store();
    uint32_t ti = s.loc(e)->table;
    return s.tables[ti].cols[s.col_index[size_t(ti) * s.stride + t]];
}

constexpr uint32_t kGroupSlots = PlacePages::kGroupPages * kPageSlots;
constexpr uint32_t kGroupRuns = kGroupSlots / kRunSlots;

// The flags of the mapping holding p, from /proc/self/smaps.
std::string vm_flags(const void* p) {
    std::ifstream f("/proc/self/smaps");
    std::string line;
    bool inside = false;
    while (std::getline(f, line)) {
        uintptr_t lo = 0, hi = 0;
        char dash = 0;
        std::istringstream head(line);
        if (head >> std::hex >> lo >> dash >> hi && dash == '-') inside = uintptr_t(p) >= lo && uintptr_t(p) < hi;
        else if (inside && line.rfind("VmFlags:", 0) == 0) return line;
    }
    return {};
}

} // namespace

TEST_CASE("memory: the lowest-first set agrees with an ordered set across all six levels") {
    Arena* a = Arena::create_private(size_t(1) << 31);
    LowBits bits;
    std::set<uint64_t> ref;
    std::mt19937_64 rng(3);
    for (uint64_t top : {uint64_t(1) << 30, (uint64_t(1) << 30) - 1, uint64_t(1) << 29}) {
        bits.insert(a, top);
        ref.insert(top);
    }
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
    while (!ref.empty()) {
        REQUIRE(bits.lowest() == *ref.begin());
        bits.erase(*ref.begin());
        ref.erase(ref.begin());
    }
    CHECK(bits.lowest() == LowBits::kNone);
    Arena::destroy(a);
}

TEST_CASE("memory: a new run of ids takes the lowest free run of slots, so live entities pack low") {
    auto w = test_world(0);
    Store& s = w->store();
    std::set<uint32_t> free;
    for (uint32_t r = 1; r < s.runs.n; ++r)
        if (!s.runs[r].live) free.insert(r);
    Apart apart;
    auto create = [&] {
        uint32_t expect = free.empty() ? uint32_t(s.runs.n) : *free.begin();
        Id e = apart(*w);
        CHECK(slot_run(s, e) == expect);
        free.erase(expect);
        return e;
    };
    std::vector<Id> ids;
    for (int i = 0; i < 20000; ++i) ids.push_back(create());
    std::shuffle(ids.begin(), ids.end(), std::mt19937(11));
    for (int i = 0; i < 10000; ++i) {
        free.insert(slot_run(s, ids[size_t(i)]));
        w->destroy(ids[size_t(i)]);
    }
    size_t top = s.runs.n;
    for (int i = 0; i < 12000; ++i) create();
    CHECK(s.runs.n == top + 2000);
    CHECK(free.empty());
}

TEST_CASE("memory: the ids of a run stand side by side until the last of them is gone, and free runs are used again lowest first") {
    auto w = test_world(0);
    Store& s = w->store();
    std::vector<Id> ids;
    for (uint32_t i = 1; i < 4 * kRunSlots; ++i) ids.push_back(w->create());
    std::map<uint64_t, uint32_t> run_at;
    for (Id e : ids) {
        const uint32_t slot = s.slot_of(e);
        REQUIRE((slot & kRunMask) == (e.v & kRunMask));
        REQUIRE(s.id_at(slot) == e);
        REQUIRE(run_at.try_emplace(id_run(e), slot_run(s, e)).first->second == slot_run(s, e));
    }
    REQUIRE(run_at.size() == 4);

    const Id last(0, 2 * kRunSlots - 1);
    REQUIRE(id_run(last) == 1);
    for (Id e : ids)
        if (id_run(e) == 2 || (id_run(e) == 1 && e != last)) w->destroy(e);
    Apart apart;
    const Id first = apart(*w), second = apart(*w);
    CHECK(slot_run(s, first) == run_at[2]);
    CHECK(slot_run(s, second) != run_at[1]);
    CHECK(w->alive(last));
    CHECK(slot_run(s, last) == run_at[1]);
    w->destroy(last);
    CHECK(slot_run(s, apart(*w)) == run_at[1]);
    for (Id e : ids) CHECK(w->alive(e) == (id_run(e) == 0 || id_run(e) == 3));
}

TEST_CASE("memory: an entity takes half of what it took, no more than before when one id in nine stays, and gives it back") {
    for (const uint32_t keep : {1u, 9u}) {
        CAPTURE(keep);
        // Before ids stood in runs these were 118 and 125.
        const size_t limit = keep == 1 ? 64 : 125;
        auto w = test_world(0);
        Store& s = w->store();
        const size_t before = held_bytes(s);
        std::vector<Id> staying, going;
        while (staying.size() < 20000) {
            std::vector<Id> next;
            for (int i = 0; i < 1000; ++i) {
                const Id e = w->create();
                w->set(e, t::Pos{});
                (e.counter() % keep ? next : staying).push_back(e);
            }
            for (Id e : going) w->destroy(e);
            going.swap(next);
            w->step();
        }
        for (Id e : going) w->destroy(e);
        steps(*w, settle_steps(size_t(64) << 20));
        const size_t held = held_bytes(s);
        MESSAGE("1 in " << keep << " stays: " << (held - before) / staying.size() << " bytes per entity");
        CHECK(held <= before + limit * staying.size());
        for (size_t i = 0; i < staying.size(); ++i) {
            w->destroy(staying[i]);
            if (i % 1000 == 999) w->step();
        }
        // A tail already waiting goes back in two turns.
        steps(*w, 2 * settle_steps(size_t(64) << 20));
        CHECK(held_bytes(s) <= before + (size_t(1) << 20));
    }
}

TEST_CASE("memory: a finished stroke, which erasers may erase, has no sparse component, so no membership of its run stays") {
    auto w = test_world(0);
    board::Library lib(*w);
    const Id stroke = ink::begin(*w, {}, {}, {}, lib.open());
    const ink::Sample line[] = {{0, 0}, {10, 5}, {20, 5}};
    ink::add(*w, stroke, line);
    CHECK(w->store().may_have_sparse(stroke));
    ink::end(*w, stroke);
    steps(*w, 3);
    REQUIRE(w->get<ink::Stroke>(stroke));
    REQUIRE(w->get<ink::Stroke>(stroke)->complete);
    CHECK(w->has<input::Erasable>(stroke));
    CHECK(!w->store().may_have_sparse(stroke));
}

TEST_CASE("memory: a step that logs much leaves its log's memory to the next steps; it goes back once they needed none of it for a while") {
    auto w = test_world(0, size_t(1) << 30);
    Store& s = w->store();
    for (size_t i = 0; i <= Store::kLogKeep; ++i) w->create();
    w->step();
    const size_t held = s.log.cap;
    CHECK(held > Store::kLogKeep);
    steps(*w, Store::kIdleSteps - 1);
    CHECK(s.log.cap == held);
    steps(*w, 1);
    CHECK(s.log.cap <= Store::kLogKeep);
    CHECK(s.log.n == 0);
}

TEST_CASE("memory: each array of a large table starts elsewhere in its huge page, so a row's values don't share places in the caches") {
    auto w = test_world(0);
    Store& s = w->store();
    std::vector<TypeId> types{w->type<t::Pos>(), w->type<t::Vel>(), w->type<t::Mass>(), w->type<t::Hit>(), w->type<t::Link>(), w->type<t::Big>()};
    std::sort(types.begin(), types.end());
    const uint32_t table = s.table_for(types.data(), uint32_t(types.size()));
    for (int i = 0; i < 100000; ++i) s.create_in(table);
    const Table& t = s.tables[table];
    REQUIRE(t.ids_reserved > 0);
    REQUIRE(t.links_reserved > 0);
    std::vector<uintptr_t> starts{uintptr_t(t.ids) % Arena::kHuge, uintptr_t(t.links) % Arena::kHuge};
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        REQUIRE(t.cols[i].reserved > 0);
        starts.push_back(uintptr_t(t.cols[i].data) % Arena::kHuge);
    }
    std::sort(starts.begin(), starts.end());
    CHECK(std::adjacent_find(starts.begin(), starts.end()) == starts.end());
}

TEST_CASE("memory: a board cleared after a peak gives back places, memberships and tails, and grows again in the same place") {
    auto w = test_world(0);
    Store& s = w->store();
    const size_t empty = held_bytes(s);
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
            w->set(e, t::Selected{uint32_t(i)});
            ids.push_back(e);
        }
        w->step();
        return ids;
    };
    std::vector<Id> ids = grow();
    Pool& pool = pool_of(*w, sel);
    std::vector<std::byte*> places(s.pages.bases.begin(), s.pages.bases.end());
    std::vector<std::byte*> members(pool.member.bases.begin(), pool.member.bases.end());
    std::byte* col = column_of(*w, ids[0], big).data;
    size_t col_bytes = size_t(kN) * sizeof(t::Big), heap = s.arena->heap_size(), ranges = s.arena->range_bytes();
    REQUIRE(column_of(*w, ids[0], big).reserved > 0);
    REQUIRE(pool.data_reserved > 0);
    CHECK(resident_pages(col, col_bytes) > 0);
    CHECK(resident_pages(pool.data, size_t(kN) * sizeof(t::Selected)) > 0);

    for (Id e : ids) w->destroy(e);
    steps(*w, settle_steps(size_t(64) << 20));
    for (PlacePage* p : s.pages.at) CHECK(!p);
    for (const PageUnit& u : s.pages.units) CHECK(u.given_back == 1);
    for (MemberPage* m : pool.member.at) CHECK(!m);
    for (const PageUnit& u : pool.member.units) CHECK(u.given_back == 1);
    CHECK(s.id_table.dropped.empty());
    CHECK(s.idle.empty());
    CHECK(held_bytes(s) <= empty + (size_t(1) << 20));
    if (kGoneAtOnce) {
        for (std::byte* b : s.pages.bases) CHECK(resident_pages(b, Arena::kHuge) == 0);
        for (std::byte* b : pool.member.bases)
            if (b) CHECK(resident_pages(b, Arena::kHuge) == 0);
        CHECK(resident_pages(col, col_bytes) == 0);
        CHECK(resident_pages(pool.data, size_t(kN) * sizeof(t::Selected)) == 0);
    }

    size_t counted = s.arena->counted_in();
    ids = grow();
    REQUIRE(s.pages.bases.n == places.size());
    for (size_t i = 0; i < places.size(); ++i) CHECK(s.pages.bases[i] == places[i]);
    for (size_t i = 0; i < members.size(); ++i) CHECK(pool.member.bases[i] == members[i]);
    CHECK(column_of(*w, ids[0], big).data == col);
    CHECK(s.arena->range_bytes() <= ranges);
    CHECK(s.arena->heap_size() <= heap + (size_t(1) << 20));
    size_t member_pages = (size_t(kN) + kPageSlots - 1) / kPageSlots;
    CHECK(s.arena->counted_in() - counted >= places.size() * Arena::kHuge + member_pages * sizeof(MemberPage) + align_up(col_bytes, Arena::kHuge) - Arena::kHuge);
    for (int i = 0; i < kN; ++i) {
        REQUIRE(w->get<t::Big>(ids[size_t(i)])->m[63] == float(-i));
        REQUIRE(w->get<t::Selected>(ids[size_t(i)])->by == uint32_t(i));
    }
}

TEST_CASE("memory: no step gives back more than its budget, counted in whole huge pages") {
    auto w = test_world(0, size_t(1) << 36);
    Store& s = w->store();
    std::vector<TypeId> types{w->type<t::Pos>(), w->type<t::Vel>(), w->type<t::Mass>(), w->type<t::Hit>(), w->type<t::Link>(), w->type<t::Big>()};
    std::sort(types.begin(), types.end());
    uint32_t table = s.table_for(types.data(), uint32_t(types.size()));
    std::vector<Id> ids;
    for (int i = 0; i < 400000; ++i) ids.push_back(s.create_in(table));
    w->step();
    const Table& t = s.tables[table];
    auto table_resident = [&] {
        size_t r = resident_pages(t.ids, t.ids_reserved) + resident_pages(t.links, t.links_reserved);
        for (uint32_t i = 0; i < t.ntypes; ++i)
            if (t.cols[i].reserved) r += resident_pages(t.cols[i].data, t.cols[i].reserved);
        return r * Arena::page_bytes();
    };
    for (Id e : ids) w->destroy(e);
    size_t given = s.arena->given_back(), resident = table_resident(), steps_giving = 0;
    for (uint64_t i = 0; i < settle_steps(size_t(256) << 20); ++i) {
        w->step();
        size_t now = s.arena->given_back(), now_resident = table_resident();
        REQUIRE(now - given <= Store::kGiveBackBytes);
        if (kGoneAtOnce) REQUIRE(resident - std::min(resident, now_resident) <= Store::kGiveBackBytes);
        steps_giving += now > given;
        given = now;
        resident = now_resident;
    }
    CHECK(steps_giving > 10);
    CHECK(t.tail.high == 0);
    CHECK(!t.tail.queued);
    if (kGoneAtOnce) CHECK(resident == 0);
}

TEST_CASE("memory: a tail goes back only above the most entries it held through the idle steps") {
    auto w = test_world(0);
    TypeId big = w->type<t::Big>();
    constexpr uint32_t kN = 200000;
    std::vector<Id> ids;
    for (uint32_t i = 0; i < kN; ++i) {
        ids.push_back(w->create());
        w->set(ids.back(), t::Big{});
    }
    w->step();
    const Tail& tail = table_of(*w, ids[0]).tail;
    std::byte* col = column_of(*w, ids[0], big).data;
    w->destroy(ids.back());
    ids.pop_back();
    steps(*w, Store::kIdleSteps - 1);
    while (ids.size() > kN / 2) {
        w->destroy(ids.back());
        ids.pop_back();
    }
    steps(*w, 8);
    CHECK(tail.queued);
    CHECK(tail.high >= kN - 1);
    size_t upper = align_up(size_t(kN) / 2 * sizeof(t::Big), Arena::kHuge), top = size_t(kN) * sizeof(t::Big);
    if (kGoneAtOnce) CHECK(resident_pages(col + upper, top - upper) > 0);
    steps(*w, settle_steps(size_t(64) << 20));
    CHECK(tail.high == kN / 2);
    CHECK(!tail.queued);
    if (kGoneAtOnce) CHECK(resident_pages(col + upper, top - upper) == 0);
    for (Id e : ids) CHECK(w->alive(e));
}

TEST_CASE("memory: a dropped id table waits the idle steps, then goes back within the budget, from a range or the heap") {
    auto check = [](World& w) {
        Store& s = w.store();
        Apart apart;
        std::vector<Id> ids;
        for (int i = 0; i < kLargeTableIds; ++i) ids.push_back(apart(w));
        w.step();
        for (Id e : ids) w.destroy(e);
        w.step();
        REQUIRE(!s.id_table.dropped.empty());
        IdRuns::Dropped first = s.id_table.dropped.front();
        CHECK(first.bytes >= Arena::kHuge);
        steps(w, Store::kIdleSteps - 2);
        CHECK(s.id_table.dropped.front().t == first.t);
        CHECK(s.id_table.dropped.front().done == 0);
        if (kGoneAtOnce) CHECK(resident_pages(first.t, first.bytes) > 0);
        steps(w, settle_steps(size_t(128) << 20));
        CHECK(s.id_table.dropped.empty());
        CHECK(s.arena->check());
        return first.t;
    };
    SUBCASE("from a range") {
        auto w = test_world(0);
        CHECK(w->store().arena->in_ranges(check(*w)));
    }
    SUBCASE("from the heap, once no range is left") {
        Arena* a = Arena::create_private(size_t(256) << 20);
        while (a->reserve_range(Arena::kHuge)) {
        }
        Store* store = Store::create(a, 0);
        if (test_slots() == Slots::Recycled) recycle(*store);
        {
            World w(store);
            CHECK(!a->in_ranges(check(w)));
            CHECK(!a->in_ranges(store->pages.bases[0]));
        }
        Arena::destroy(a);
    }
}

TEST_CASE("memory: the id table shrinks to fit as a board is cleared, a few buckets per change and the rest on idle steps") {
    for (uint32_t survivors : {0u, 10u, 5000u}) {
        auto w = test_world(0);
        Store& s = w->store();
        Apart apart;
        std::vector<Id> ids;
        for (int i = 0; i < 200000; ++i) ids.push_back(apart(*w));
        std::shuffle(ids.begin(), ids.end(), std::mt19937(survivors));
        uint64_t most = 0;
        while (ids.size() > survivors) {
            const IdRuns::Entry* old = s.id_table.old;
            uint64_t moved = s.id_table.moved;
            w->destroy(ids.back());
            ids.pop_back();
            if (old && s.id_table.old == old) most = std::max(most, s.id_table.moved - moved);
        }
        CHECK(most <= IdRuns::kMostPerChange);
        steps(*w, settle_steps(size_t(64) << 20) + Store::kIdleSteps);
        CHECK(!s.id_table.old);
        CHECK(s.id_table.dropped.empty());
        CHECK(s.id_table.bytes() <= std::max<size_t>(survivors, 16) * 8 * sizeof(IdRuns::Entry));
        for (Id e : ids) CHECK(w->alive(e));
    }
}

TEST_CASE("memory: a shrink the deletes left unfinished ends on idle steps, within the budget") {
    auto w = test_world(0);
    Store& s = w->store();
    Apart apart;
    std::vector<Id> ids;
    for (int i = 0; i < 200000; ++i) ids.push_back(apart(*w));
    w->step();
    while (!s.id_table.old && !ids.empty()) {
        w->destroy(ids.back());
        ids.pop_back();
    }
    REQUIRE(s.id_table.old);
    size_t given = s.arena->given_back();
    for (uint64_t i = 0; i < settle_steps(size_t(64) << 20) + Store::kIdleSteps; ++i) {
        w->step();
        REQUIRE(s.arena->given_back() - given <= Store::kGiveBackBytes);
        given = s.arena->given_back();
    }
    CHECK(!s.id_table.old);
    CHECK(s.id_table.dropped.empty());
    CHECK(s.id_table.bytes() <= ids.size() * 8 * sizeof(IdRuns::Entry));
    for (size_t i = 0; i < ids.size(); i += 97) CHECK(w->alive(ids[i]));
}

TEST_CASE("memory: a board that grows again within the idle steps reuses the id tables still waiting") {
    auto w = test_world(0);
    Store& s = w->store();
    Apart apart;
    auto grow = [&] {
        std::vector<Id> ids;
        for (int i = 0; i < 200000; ++i) ids.push_back(apart(*w));
        w->step();
        return ids;
    };
    std::vector<Id> ids = grow();
    size_t ranges = s.arena->range_bytes();
    for (Id e : ids) w->destroy(e);
    steps(*w, 10);
    REQUIRE(!s.id_table.dropped.empty());
    ids = grow();
    CHECK(s.arena->range_bytes() <= ranges);
    for (size_t i = 0; i < ids.size(); i += 101) CHECK(w->alive(ids[i]));
    steps(*w, settle_steps(size_t(64) << 20));
    for (size_t i = 0; i < ids.size(); i += 101) CHECK(w->alive(ids[i]));
}

TEST_CASE("memory: membership pages go back one by one around scattered members that stay") {
    auto w = test_world(0);
    Store& s = w->store();
    Pool& pool = pool_of(*w, w->type<t::Selected>());
    std::vector<Id> ids;
    for (int i = 0; i < 200000; ++i) {
        ids.push_back(w->create());
        w->set(ids.back(), t::Selected{uint32_t(i)});
    }
    w->step();
    std::set<uint32_t> kept;
    for (Id e : ids) {
        uint32_t pg = s.slot_of(e) >> kPageBits;
        if (pg % 8 == 0 && kept.insert(pg).second) continue;
        w->destroy(e);
    }
    steps(*w, settle_steps(size_t(16) << 20));
    for (uint32_t pg = 0; pg < pool.member.units.n; ++pg) CHECK(bool(pool.member.units[pg].given_back) == !kept.count(pg));
    // No id has run 0, so its part of the first page was never written.
    const size_t unwritten = kRunSlots * sizeof(uint32_t) & ~(Arena::page_bytes() - 1);
    if (kGoneAtOnce) {
        CHECK(resident_pages(pool.member.bases[0], Arena::kHuge) * Arena::page_bytes() == kept.size() * sizeof(MemberPage) - unwritten);
        CHECK(resident_pages(pool.member.bases[0], unwritten) == 0);
    }
    size_t found = 0;
    for (size_t i = 0; i < ids.size(); ++i)
        if (const auto* member = w->get<t::Selected>(ids[i])) {
            CHECK(member->by == uint32_t(i));
            ++found;
        }
    CHECK(found == kept.size());
}

TEST_CASE("memory: a group that emptied again goes back on its own time, not behind later ones") {
    auto w = test_world(0);
    Store& s = w->store();
    Apart apart;
    std::vector<Id> low, a, b;
    while (s.runs.n < kGroupRuns) low.push_back(apart(*w));
    while (s.runs.n < 2 * kGroupRuns) a.push_back(apart(*w));
    while (s.runs.n < 2 * kGroupRuns + 100) b.push_back(apart(*w));
    for (Id e : a) w->destroy(e);
    steps(*w, 10);
    Id again = apart(*w);
    REQUIRE(s.slot_of(again) / kGroupSlots == 1);
    steps(*w, 40);
    w->destroy(again);
    steps(*w, 10);
    for (Id e : b) w->destroy(e);
    steps(*w, Store::kIdleSteps - 10);
    CHECK(!s.pages.units[1].given_back);
    steps(*w, 1);
    CHECK(s.pages.units[1].given_back);
    CHECK(!s.pages.units[2].given_back);
    steps(*w, 10);
    CHECK(s.pages.units[2].given_back);
}

TEST_CASE("memory: the waiting queue holds one entry per group, table or pool however hard slots churn") {
    auto w = test_world(0);
    Store& s = w->store();
    Apart apart;
    std::vector<Id> ids;
    while (s.runs.n <= kGroupRuns) ids.push_back(apart(*w));
    w->step();
    size_t most = 0;
    for (int step = 0; step < 300; ++step) {
        for (int i = 0; i < 10000; ++i) {
            w->destroy(ids.back());
            ids.back() = apart(*w);
        }
        w->step();
        most = std::max(most, s.idle.size());
    }
    CHECK(most <= 4);
    CHECK(s.idle.items.cap <= 64);
    for (Id e : ids) CHECK(w->alive(e));
}

TEST_CASE("memory: an id whose pages went back misses without touching them, and the slot serves again once reused") {
    auto w = test_world(0);
    Store& s = w->store();
    TypeId pos = w->type<t::Pos>();
    Apart apart;
    struct Made {
        Id id;
        uint32_t slot;
    };
    std::vector<Made> made;
    while (s.runs.n < 2 * kGroupRuns + 100) {
        Id e = apart(*w);
        w->set(e, t::Pos{float(s.slot_of(e)), 0});
        made.push_back({e, s.slot_of(e)});
    }
    for (const Made& m : made)
        if (m.slot >= kGroupSlots) w->destroy(m.id);
    steps(*w, settle_steps(size_t(16) << 20));
    CHECK(!s.pages.units[0].given_back);
    CHECK(s.pages.units[1].given_back);
    CHECK(s.pages.units[2].given_back);
    Id gone;
    for (const Made& m : made) {
        if (m.slot < kGroupSlots) {
            REQUIRE(s.slot_of(m.id) == m.slot);
            REQUIRE(w->get<t::Pos>(m.id)->x == float(m.slot));
            continue;
        }
        if (m.slot == kGroupSlots) gone = m.id;
        REQUIRE(!s.alive(m.id));
        REQUIRE(!s.get(m.id, pos));
        REQUIRE(!s.loc(m.id));
    }
    for (uint32_t pg = PlacePages::kGroupPages; pg < s.pages.at.n; ++pg) CHECK(!s.pages.at[pg]);
    if (kGoneAtOnce)
        for (uint32_t g : {1u, 2u}) CHECK(resident_pages(s.pages.bases[g], Arena::kHuge) == 0);

    REQUIRE(gone);
    Id fresh = apart(*w);
    CHECK(s.slot_of(fresh) == kGroupSlots);
    CHECK(!s.pages.units[1].given_back);
    CHECK(s.pages.units[2].given_back);
    CHECK(!s.alive(gone));
    CHECK(s.alive(fresh));
    w->set(fresh, t::Pos{7, 7});
    CHECK(w->get<t::Pos>(fresh)->x == 7);
}

TEST_CASE("memory: a group that empties and fills again within the idle steps stays") {
    auto w = test_world(0);
    Store& s = w->store();
    Apart apart;
    std::vector<Id> low, high;
    while (s.runs.n < kGroupRuns) low.push_back(apart(*w));
    while (s.runs.n < kGroupRuns + 100) high.push_back(apart(*w));
    for (Id e : high) w->destroy(e);
    steps(*w, Store::kIdleSteps - 10);
    for (Id& e : high) e = apart(*w);
    steps(*w, 20);
    CHECK(!s.pages.units[1].given_back);
    CHECK(s.pages.at[PlacePages::kGroupPages]);
    for (Id e : high) w->destroy(e);
    steps(*w, Store::kIdleSteps - 10);
    CHECK(!s.pages.units[1].given_back);
    steps(*w, 20);
    CHECK(s.pages.units[1].given_back);
    CHECK(!s.pages.units[0].given_back);
    for (Id e : low) CHECK(w->alive(e));
}

TEST_CASE("memory: groups of places use huge pages, membership groups small ones, both in their own ranges") {
    auto w = test_world(0);
    Store& s = w->store();
    for (int i = 0; i < 10000; ++i) w->set(w->create(), t::Selected{1});
    std::byte* places = s.pages.bases[0];
    std::byte* mem = pool_of(*w, w->type<t::Selected>()).member.bases[0];
    for (std::byte* b : {places, mem}) {
        CHECK(s.arena->in_ranges(b));
        CHECK(uintptr_t(b) % Arena::kHuge == 0);
    }
#if defined(__linux__) && defined(MADV_NOHUGEPAGE)
    CHECK(vm_flags(mem).find(" nh") != std::string::npos);
    CHECK(vm_flags(places).find(" nh") == std::string::npos);
#endif
}

TEST_CASE("memory: memory handed back to the arena reads as zeros when taken again, so it needs no recommit") {
    Arena* a = Arena::create_private(size_t(1) << 30);
    auto* r = static_cast<std::byte*>(a->reserve_range(size_t(4) << 20));
    std::memset(r, 7, size_t(4) << 20);
    a->release_range(r, size_t(4) << 20);
    REQUIRE(a->reserve_range(size_t(4) << 20) == r);
    CHECK(r[size_t(1) << 20] == std::byte{0});
    auto* h = static_cast<std::byte*>(a->alloc(size_t(8) << 20));
    std::memset(h, 7, size_t(8) << 20);
    a->free(h);
    auto* again = static_cast<std::byte*>(a->alloc(size_t(8) << 20));
    REQUIRE(again == h);
    CHECK(again[size_t(4) << 20] == std::byte{0});
    CHECK(a->check());
    Arena::destroy(a);
}

TEST_CASE("memory: a board saved through a peak, a clear and growing again loads exactly") {
    ScratchDir dir;
    auto w = test_world(0, size_t(1) << 30);
    std::vector<Id> ids;
    auto grow = [&](float tag) {
        for (int i = 0; i < 70000; ++i) {
            Id e = w->create();
            w->set(e, t::Pos{tag, float(i)});
            if (i % 2) w->set(e, t::Selected{uint32_t(i)});
            ids.push_back(e);
        }
        w->step();
    };
    {
        save::Saver saver(*w, dir.path, 5);
        grow(1);
        for (Id e : ids) w->destroy(e);
        ids.clear();
        steps(*w, settle_steps(size_t(32) << 20));
        REQUIRE(w->store().pages.units.n == 1);
        REQUIRE(w->store().pages.units[0].given_back);
        grow(2);
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(l.world->store().live_entities() == w->store().live_entities());
    CHECK(l.world->store().id_table.live == w->store().id_table.live);
    for (size_t i = 0; i < ids.size(); ++i) {
        REQUIRE(l.world->alive(ids[i]));
        REQUIRE(l.world->get<t::Pos>(ids[i])->y == float(i));
        REQUIRE(l.world->get<t::Pos>(ids[i])->x == 2);
        REQUIRE(l.world->has<t::Selected>(ids[i]) == bool(i % 2));
    }
}

#if defined(__linux__)
TEST_CASE("memory: on a shared arena the pages that go back are gone for every process that maps it") {
    void* addr = reinterpret_cast<void*>(uintptr_t(0x7c0000000000));
    size_t reserve = size_t(1) << 32;
    int fd = -1;
    Arena* a = Arena::create_shared(reserve, addr, &fd);
    Store* store = Store::create(a, 0);
    a->root = store;
    if (test_slots() == Slots::Recycled) recycle(*store);
    {
        World w(store);
        Apart apart;
        std::vector<Id> ids;
        for (int i = 0; i < kLargeTableIds; ++i) {
            Id e = apart(w);
            w.set(e, t::Big{});
            w.set(e, t::Selected{uint32_t(i)});
            ids.push_back(e);
        }
        w.step();
        std::byte* col = column_of(w, ids[0], w.type<t::Big>()).data;
        size_t col_bytes = ids.size() * sizeof(t::Big);
        CHECK(resident_pages(col, col_bytes) > 0);
        for (Id e : ids) w.destroy(e);
        w.step();
        REQUIRE(!store->id_table.dropped.empty());
        CHECK(resident_pages(store->id_table.dropped.front().t, store->id_table.dropped.front().bytes) > 0);
        steps(w, settle_steps(size_t(160) << 20));
        CHECK(store->id_table.dropped.empty());
        CHECK(resident_pages(col, col_bytes) == 0);
        for (std::byte* b : store->pages.bases) CHECK(resident_pages(b, Arena::kHuge) == 0);
        for (std::byte* b : pool_of(w, w.type<t::Selected>()).member.bases) CHECK(resident_pages(b, Arena::kHuge) == 0);

        pid_t pid = fork();
        if (pid == 0) {
            // The code process maps the arena afresh and finds the given-back pages gone and never read.
            munmap(addr, reserve);
            Arena* b = Arena::attach(fd, addr, reserve);
            auto* s = static_cast<Store*>(b->root);
            bool ok = b->check() && s->id_table.live == 0 && resident_pages(col, col_bytes) == 0;
            for (uint32_t pg = 0; pg < s->pages.at.n; ++pg) ok &= !s->pages.at[pg];
            for (const PageUnit& u : s->pages.units) ok &= u.given_back;
            for (std::byte* b : s->pages.bases) ok &= resident_pages(b, Arena::kHuge) == 0;
            _exit(ok ? 0 : 3);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        REQUIRE(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        Id e = w.create();
        CHECK(w.alive(e));
        CHECK(slot_run(*store, e) == 1);
    }
    Arena::destroy(a);
    close(fd);
}

namespace {

// A board as a main node has it, in an arena shared with a code process.
struct SharedBoard {
    static constexpr size_t kReserve = size_t(1) << 36;
    int fd = -1;
    Arena* arena;
    std::unique_ptr<World> world;

    explicit SharedBoard(bool refuse = false) : arena(Arena::create_shared(kReserve, reinterpret_cast<void*>(uintptr_t(0x7c0000000000)), &fd)) {
        // Where huge pages are ruled out, the kernel refuses them as an old one does.
        if (refuse) arena->no_huge_pages(arena, kReserve);
        Store* store = Store::create(arena, 0);
        arena->root = store;
        if (test_slots() == Slots::Recycled) recycle(*store);
        world = std::make_unique<World>(store);
    }
    ~SharedBoard() {
        world.reset();
        Arena::destroy(arena);
        close(fd);
    }
    // Bytes of the shared memory that the system holds.
    size_t held() const {
        struct stat s {};
        REQUIRE(fstat(fd, &s) == 0);
        return size_t(s.st_blocks) * 512;
    }
    // Bytes that stand in huge pages here, from /proc/self/smaps.
    size_t huge() const {
        std::ifstream f("/proc/self/smaps");
        std::string line;
        bool inside = false;
        size_t kb = 0;
        while (std::getline(f, line)) {
            uintptr_t lo = 0, hi = 0;
            char dash = 0;
            std::string key;
            size_t n = 0;
            std::istringstream head(line), field(line);
            if (head >> std::hex >> lo >> dash >> hi && dash == '-') inside = lo >= uintptr_t(arena) && hi <= uintptr_t(arena) + kReserve;
            else if (inside && field >> key >> n && key == "ShmemPmdMapped:") kb += n;
        }
        return kb << 10;
    }
    // Few in a step, so that its log and its lists hold little.
    void add(std::vector<Id>& ids, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) {
            ids.push_back(world->create({}, t::Link{}));
            if (i % 1000 == 999) world->step();
        }
    }
};

// The most entities whose Links fit in 2 MB: 87,381.
constexpr uint32_t kSmallBoard = uint32_t(Arena::kHuge / sizeof(t::Link));

} // namespace

TEST_CASE("memory: an array in shared memory that has outgrown 2 MB grows on in huge pages") {
    SharedBoard board;
    std::vector<Id> ids;
    board.add(ids, 300000);
    const size_t whole = (ids.size() * sizeof(t::Link)) / Arena::kHuge - 1;
    CHECK(board.huge() >= whole * Arena::kHuge);
    CHECK(board.arena->asks_huge_pages());
    for (Id id : ids) REQUIRE(board.world->get<t::Link>(id)->target == Id{});
}

TEST_CASE("memory: a board in shared memory with few entities holds as much as with small pages") {
    std::vector<size_t> held;
    for (const bool refuse : {false, true}) {
        SharedBoard board(refuse);
        std::vector<Id> ids;
        board.add(ids, kSmallBoard);
        CHECK(board.huge() == 0);
        held.push_back(board.held());
    }
    CHECK(held[0] < held[1] + Arena::kHuge / 8);
}

TEST_CASE("memory: huge pages waste less than 2 MB for each array that holds more than 2 MB") {
    std::vector<size_t> held;
    for (const bool refuse : {false, true}) {
        SharedBoard board(refuse);
        std::vector<Id> ids;
        for (const uint32_t n : {100000u, 400000u}) {
            board.add(ids, n - uint32_t(ids.size()));
            held.push_back(board.held());
        }
    }
    // Of the arrays only the Links hold more than 2 MB at 100,000; at 400,000 the ids and what leads to parents do too.
    CHECK(held[0] < held[2] + Arena::kHuge);
    CHECK(held[1] < held[3] + 3 * Arena::kHuge);
}

TEST_CASE("memory: a kernel that refuses huge pages is asked once, and small pages serve") {
    SharedBoard board(true);
    REQUIRE(board.arena->asks_huge_pages());
    std::vector<Id> ids;
    board.add(ids, 300000);
    CHECK(!board.arena->asks_huge_pages());
    CHECK(board.huge() == 0);
    for (size_t i = 0; i < ids.size(); ++i) board.world->write<t::Link>(ids[i])->target = ids[ids.size() - 1 - i];
    for (size_t i = 0; i < ids.size(); ++i) REQUIRE(board.world->get<t::Link>(ids[i])->target == ids[ids.size() - 1 - i]);
}

TEST_CASE("memory: huge pages of a shared arena go back in full, within the step's budget, and come again") {
    SharedBoard board;
    std::vector<Id> ids;
    board.add(ids, 300000);
    const size_t grown = board.huge(), full = board.held();
    REQUIRE(grown > 0);
    for (size_t i = 0; i < ids.size(); ++i) {
        board.world->destroy(ids[i]);
        if (i % 1000 == 999) board.world->step();
    }
    ids.clear();
    for (uint64_t i = 0; i < settle_steps(full); ++i) {
        const size_t before = board.held();
        board.world->step();
        REQUIRE(before <= board.held() + Store::kGiveBackBytes);
    }
    CHECK(board.huge() == 0);
    board.add(ids, 300000);
    CHECK(board.huge() == grown);
}
#endif
