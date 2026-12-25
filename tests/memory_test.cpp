// Memory after a peak: lowest-first runs of slots, and pages that held nothing for the idle steps going back within the budget.
#include <sys/mman.h>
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
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

// Ids a run apart that fill an id table of 4 MB, which goes to a range and back in huge pages.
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

constexpr uint32_t kGroupSlots = RecPages::kGroupPages * kPageSlots;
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

TEST_CASE("memory: a new run of ids takes the lowest free run of slots, so live elements pack low") {
    auto w = test_world(0);
    Store& s = w->store();
    std::set<uint32_t> free;
    for (uint32_t r = 1; r < s.runs.n; ++r)
        if (!s.runs[r].live) free.insert(r);
    Apart apart;
    auto create = [&] {
        uint32_t expect = free.empty() ? uint32_t(s.runs.n) : *free.begin();
        Id e = apart(*w);
        CHECK(run_of(s, e) == expect);
        free.erase(expect);
        return e;
    };
    std::vector<Id> ids;
    for (int i = 0; i < 20000; ++i) ids.push_back(create());
    std::shuffle(ids.begin(), ids.end(), std::mt19937(11));
    for (int i = 0; i < 10000; ++i) {
        free.insert(run_of(s, ids[size_t(i)]));
        w->destroy(ids[size_t(i)]);
    }
    size_t top = s.runs.n;
    for (int i = 0; i < 12000; ++i) create();
    CHECK(s.runs.n == top + 2000);
    CHECK(free.empty());
}

TEST_CASE("memory: the ids of a run stand side by side in one run of slots, which stays until the last of them is gone") {
    auto w = test_world(0);
    Store& s = w->store();
    size_t entries = s.spans.live;
    std::vector<Id> ids;
    for (uint32_t i = 0; i < 3 * kRunSlots; ++i) ids.push_back(w->create());
    std::map<uint64_t, uint32_t> runs;
    for (Id e : ids) {
        uint32_t slot = s.slot_of(e);
        CHECK((slot & kRunMask) == (e.v & kRunMask));
        CHECK(s.id_at(slot) == e);
        CHECK(runs.try_emplace(id_run(e), run_of(s, e)).first->second == run_of(s, e));
    }
    CHECK(runs.size() == 4);
    std::vector<Id> second;
    for (Id e : ids)
        if (id_run(e) == 1) second.push_back(e);
    uint32_t run = run_of(s, second[0]);
    for (size_t i = 0; i + 1 < second.size(); ++i) w->destroy(second[i]);
    CHECK(s.runs[run].live == 1);
    CHECK(w->alive(second.back()));
    w->destroy(second.back());
    CHECK(!s.runs[run].live);
    for (Id e : ids) CHECK(w->alive(e) == (id_run(e) != 1));
    CHECK(s.spans.live == entries + 3);
    for (Id e : ids) w->destroy(e);
    CHECK(s.spans.live == entries);
}

TEST_CASE("memory: a board cleared after a peak gives back records, memberships and tails, and grows again in the same place") {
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
            w->set(e, t::Selected{uint32_t(i)});
            ids.push_back(e);
        }
        w->step();
        return ids;
    };
    std::vector<Id> ids = grow();
    Pool& pool = pool_of(*w, sel);
    std::vector<std::byte*> records(s.pages.bases.begin(), s.pages.bases.end());
    std::vector<std::byte*> members(pool.member.bases.begin(), pool.member.bases.end());
    std::byte* col = column_of(*w, ids[0], big).data;
    size_t col_bytes = size_t(kN) * sizeof(t::Big), heap = s.arena->heap_size(), ranges = s.arena->range_bytes();
    REQUIRE(column_of(*w, ids[0], big).reserved > 0);
    REQUIRE(pool.data_reserved > 0);
    CHECK(resident_pages(col, col_bytes) > 0);
    CHECK(resident_pages(pool.data, size_t(kN) * sizeof(t::Selected)) > 0);

    for (Id e : ids) w->destroy(e);
    steps(*w, settle_steps(size_t(64) << 20));
    for (RecPage* p : s.pages.at) CHECK(!p);
    for (const PageUnit& u : s.pages.units) CHECK(u.given_back == 1);
    for (MemberPage* m : pool.member.at) CHECK(!m);
    for (const PageUnit& u : pool.member.units) CHECK(u.given_back == 1);
    CHECK(s.spans.dropped.empty());
    CHECK(s.idle.empty());
    if (kGoneAtOnce) {
        for (std::byte* b : s.pages.bases) CHECK(resident_pages(b, Arena::kHuge) == 0);
        for (std::byte* b : pool.member.bases)
            if (b) CHECK(resident_pages(b, Arena::kHuge) == 0);
        CHECK(resident_pages(col, col_bytes) == 0);
        CHECK(resident_pages(pool.data, size_t(kN) * sizeof(t::Selected)) == 0);
    }

    size_t counted = s.arena->counted_in();
    ids = grow();
    REQUIRE(s.pages.bases.n == records.size());
    for (size_t i = 0; i < records.size(); ++i) CHECK(s.pages.bases[i] == records[i]);
    for (size_t i = 0; i < members.size(); ++i) CHECK(pool.member.bases[i] == members[i]);
    CHECK(column_of(*w, ids[0], big).data == col);
    CHECK(s.arena->range_bytes() <= ranges);
    CHECK(s.arena->heap_size() <= heap + (size_t(1) << 20));
    size_t member_pages = (size_t(kN) + kPageSlots - 1) / kPageSlots;
    CHECK(s.arena->counted_in() - counted >= records.size() * Arena::kHuge + member_pages * sizeof(MemberPage) + align_up(col_bytes, Arena::kHuge) - Arena::kHuge);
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
        REQUIRE(!s.spans.dropped.empty());
        IdSpans::Dropped first = s.spans.dropped.front();
        CHECK(first.bytes >= Arena::kHuge);
        steps(w, Store::kIdleSteps - 2);
        CHECK(s.spans.dropped.front().t == first.t);
        CHECK(s.spans.dropped.front().done == 0);
        if (kGoneAtOnce) CHECK(resident_pages(first.t, first.bytes) > 0);
        steps(w, settle_steps(size_t(128) << 20));
        CHECK(s.spans.dropped.empty());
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
            const IdSpans::Entry* old = s.spans.old;
            uint64_t moved = s.spans.moved;
            w->destroy(ids.back());
            ids.pop_back();
            if (old && s.spans.old == old) most = std::max(most, s.spans.moved - moved);
        }
        CHECK(most <= IdSpans::kMostPerChange);
        steps(*w, settle_steps(size_t(64) << 20) + Store::kIdleSteps);
        CHECK(!s.spans.old);
        CHECK(s.spans.dropped.empty());
        CHECK(s.spans.bytes() <= std::max<size_t>(survivors, 16) * 8 * sizeof(IdSpans::Entry));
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
    while (!s.spans.old && !ids.empty()) {
        w->destroy(ids.back());
        ids.pop_back();
    }
    REQUIRE(s.spans.old);
    size_t given = s.arena->given_back();
    for (uint64_t i = 0; i < settle_steps(size_t(64) << 20) + Store::kIdleSteps; ++i) {
        w->step();
        REQUIRE(s.arena->given_back() - given <= Store::kGiveBackBytes);
        given = s.arena->given_back();
    }
    CHECK(!s.spans.old);
    CHECK(s.spans.dropped.empty());
    CHECK(s.spans.bytes() <= ids.size() * 8 * sizeof(IdSpans::Entry));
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
    REQUIRE(!s.spans.dropped.empty());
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
    // No id has run 0, so its part of the first page was never written; every other part of a kept page is there.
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
    while (s.runs.n < 2 * kGroupRuns + 1000) {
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
    for (uint32_t pg = RecPages::kGroupPages; pg < s.pages.at.n; ++pg) CHECK(!s.pages.at[pg]);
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
    while (s.runs.n < kGroupRuns + 1000) high.push_back(apart(*w));
    for (Id e : high) w->destroy(e);
    steps(*w, Store::kIdleSteps - 10);
    for (Id& e : high) e = apart(*w);
    steps(*w, 20);
    CHECK(!s.pages.units[1].given_back);
    CHECK(s.pages.at[RecPages::kGroupPages]);
    for (Id e : high) w->destroy(e);
    steps(*w, Store::kIdleSteps - 10);
    CHECK(!s.pages.units[1].given_back);
    steps(*w, 20);
    CHECK(s.pages.units[1].given_back);
    CHECK(!s.pages.units[0].given_back);
    for (Id e : low) CHECK(w->alive(e));
}

TEST_CASE("memory: record groups use huge pages, membership groups small ones, both in their own ranges") {
    auto w = test_world(0);
    Store& s = w->store();
    for (int i = 0; i < 10000; ++i) w->set(w->create(), t::Selected{1});
    std::byte* rec = s.pages.bases[0];
    std::byte* mem = pool_of(*w, w->type<t::Selected>()).member.bases[0];
    for (std::byte* b : {rec, mem}) {
        CHECK(s.arena->in_ranges(b));
        CHECK(uintptr_t(b) % Arena::kHuge == 0);
    }
#if defined(__linux__) && defined(MADV_NOHUGEPAGE)
    CHECK(vm_flags(mem).find(" nh") != std::string::npos);
    CHECK(vm_flags(rec).find(" nh") == std::string::npos);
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
        REQUIRE(w->store().pages.units[0].given_back);
        grow(2);
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(live_elements(l.world->store()) == live_elements(w->store()));
    CHECK(l.world->store().spans.live == w->store().spans.live);
    for (size_t i = 0; i < ids.size(); ++i) {
        REQUIRE(l.world->alive(ids[i]));
        REQUIRE(l.world->get<t::Pos>(ids[i])->y == float(i));
        REQUIRE(l.world->get<t::Pos>(ids[i])->x == 2);
        REQUIRE(l.world->has<t::Selected>(ids[i]) == bool(i % 2));
    }
}

#if defined(__linux__)
TEST_CASE("memory: the huge pages a shared arena asked for go back, for ids made in order and for ids quite alone") {
    for (bool alone : {false, true}) {
        CAPTURE(alone);
        int fd = -1;
        Arena* a = Arena::create_shared(size_t(1) << 34, reinterpret_cast<void*>(uintptr_t(0x7c0000000000)), &fd);
        Store* store = Store::create(a, 0);
        {
            World w(store);
            Apart apart;
            std::vector<Id> ids;
            for (int i = 0; i < (alone ? 100000 : 300000); ++i) {
                ids.push_back(alone ? apart(w) : w.create());
                w.set(ids.back(), t::Big{});
                w.set(ids.back(), t::Selected{uint32_t(i)});
            }
            w.step();
            std::byte* col = column_of(w, ids[0], w.type<t::Big>()).data;
            size_t col_bytes = ids.size() * sizeof(t::Big);
            auto resident_mb = [&] {
                size_t pages = resident_pages(col, col_bytes);
                for (std::byte* b : store->pages.bases) pages += resident_pages(b, Arena::kHuge);
                for (std::byte* b : pool_of(w, w.type<t::Selected>()).member.bases)
                    if (b) pages += resident_pages(b, Arena::kHuge);
                return double(pages * Arena::page_bytes()) / double(1 << 20);
            };
            const double peak = resident_mb();
            for (Id e : ids) w.destroy(e);
            steps(w, settle_steps(size_t(160) << 20));
            const double soon = resident_mb();
            // What ids quite alone hold is as much for each as a whole run of places, and takes its time to go.
            steps(w, size_t(peak * (1 << 20)) / Store::kGiveBackBytes);
            const double end = resident_mb();
            MESSAGE(ids.size() << " ids: " << peak << " MB, " << soon << " MB after the steps for 160 MB, " << end << " MB after the steps for all of it");
            CHECK(peak > 0);
            if (!alone) CHECK(soon == 0);
            CHECK(end == 0);
        }
        Arena::destroy(a);
        close(fd);
    }
}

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
        REQUIRE(!store->spans.dropped.empty());
        CHECK(resident_pages(store->spans.dropped.front().t, store->spans.dropped.front().bytes) > 0);
        steps(w, settle_steps(size_t(160) << 20));
        CHECK(store->spans.dropped.empty());
        CHECK(resident_pages(col, col_bytes) == 0);
        for (std::byte* b : store->pages.bases) CHECK(resident_pages(b, Arena::kHuge) == 0);
        for (std::byte* b : pool_of(w, w.type<t::Selected>()).member.bases) CHECK(resident_pages(b, Arena::kHuge) == 0);

        pid_t pid = fork();
        if (pid == 0) {
            // The board process maps the arena afresh and finds the given-back pages gone and never read.
            munmap(addr, reserve);
            Arena* b = Arena::attach(fd, addr, reserve);
            auto* s = static_cast<Store*>(b->root);
            bool ok = b->check() && s->spans.live == 0 && resident_pages(col, col_bytes) == 0;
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
        CHECK(run_of(*store, e) == 1);
    }
    Arena::destroy(a);
    close(fd);
}
#endif
