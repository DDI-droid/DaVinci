#include <doctest/doctest.h>

#include <cmath>
#include <cstddef>
#include <cstring>
#include <unistd.h>

#include "davinci/sync.hpp"
#include "index_cases.hpp"

#include <map>
#include <random>
#include <set>

#include "davinci/framework.hpp"
#include "test_components.hpp"

using namespace dv;

namespace gap_test {
// As in ViewState four bytes lie between its fields; its memory held something else before.
struct Gapped {
    static inline int before = 0;
    float zoom;
    Id shown;
    Gapped() {
        std::memset(static_cast<void*>(this), before, sizeof(*this));
        zoom = 1;
        shown = Id{};
    }
};
} // namespace gap_test
DV_FIELDS(gap_test::Gapped, zoom, shown)

TEST_CASE("reflection: a type's defaults are its fields' and zeros between them, whatever their memory held before") {
    using gap_test::Gapped;
    std::vector<std::byte> fields(sizeof(Gapped));
    const float zoom = 1;
    std::memcpy(fields.data() + offsetof(Gapped, zoom), &zoom, sizeof(zoom));
    for (const int before : {0xAB, 0x5C}) {
        CAPTURE(before);
        Gapped::before = before;
        CHECK((describe<Gapped>().defaults == fields));
    }
}

INDEX_CASE("ids: device and counter, never reused") {
    auto w = make_world(3, size_t(1) << 30, ix);
    Id a = w->create();
    Id b = w->create();
    CHECK(a.device() == 3);
    CHECK(b.counter() == a.counter() + 1);
    w->destroy(a);
    Id c = w->create();
    CHECK(c != a);
    CHECK(!w->alive(a));
    CHECK(w->alive(c));
}

INDEX_CASE("reflection: fields, nested vectors, arrays and ids") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const TypeInfo& link = w->store().type(w->type<t::Link>());
    REQUIRE(link.fields.size() == 2);
    CHECK(link.fields[0].name.view() == "target");
    CHECK(link.fields[0].kind == Scalar::Id);
    CHECK(link.fields[1].name.view() == "more");
    CHECK(link.fields[1].count == 2);
    const TypeInfo& tag = w->store().type(w->type<t::Frozen>());
    CHECK((tag.flags & kTypeTag) != 0);
    CHECK(tag.size == 0);
    CHECK(w->store().type(w->type<t::Selected>()).storage == Storage::Sparse);
}

INDEX_CASE("components: values survive moves between tables") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<Id> ids;
    for (int i = 0; i < 1000; ++i) {
        Id e = w->create();
        w->set(e, t::Pos{float(i), float(-i)});
        if (i % 2) w->set(e, t::Vel{1, 2});
        if (i % 3 == 0) w->add<t::Frozen>(e);
        if (i % 5 == 0) w->set(e, t::Selected{uint32_t(i)});
        ids.push_back(e);
    }
    for (int i = 0; i < 1000; i += 7) w->remove<t::Vel>(ids[i]);
    for (int i = 0; i < 1000; ++i) {
        Id e = ids[i];
        REQUIRE(w->get<t::Pos>(e));
        CHECK(w->get<t::Pos>(e)->x == float(i));
        CHECK(w->has<t::Vel>(e) == (i % 2 == 1 && i % 7 != 0));
        CHECK(w->has<t::Frozen>(e) == (i % 3 == 0));
        CHECK(w->has<t::Selected>(e) == (i % 5 == 0));
        if (i % 5 == 0) CHECK(w->get<t::Selected>(e)->by == uint32_t(i));
    }
}

INDEX_CASE("components: more types than the first stride") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id e = w->create();
    std::vector<TypeId> types;
    for (int i = 0; i < 300; ++i) {
        TypeDesc d;
        d.name = "agent.T" + std::to_string(i);
        d.size = 8;
        d.align = 8;
        d.storage = i % 2 ? Storage::Sparse : Storage::Table;
        d.fields.push_back({"v", 0, 8, 1, Scalar::U64});
        types.push_back(w->component(d));
    }
    for (int i = 0; i < 300; i += 3) {
        uint64_t v = uint64_t(i) * 11;
        w->set_raw(e, types[i], &v);
    }
    for (int i = 0; i < 300; ++i) {
        auto* p = static_cast<const uint64_t*>(w->store().get(e, types[i]));
        if (i % 3 == 0) {
            REQUIRE(p);
            CHECK(*p == uint64_t(i) * 11);
        } else {
            CHECK(!p);
        }
    }
}

INDEX_CASE("changes: each changed component is reported once, with moves and deletes") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    Id a = w->create(), b = w->create(), c = w->create();
    w->set(a, t::Pos{1, 1});
    w->set(b, t::Pos{2, 2});
    w->set(c, t::Pos{3, 3});
    s.drain_changes([](Id, TypeId, const void*) {});
    s.log.clear();

    w->write<t::Pos>(a)->x = 10;
    w->set(b, t::Vel{1, 1});
    w->destroy(c);
    std::multiset<std::pair<uint64_t, TypeId>> seen;
    s.drain_changes([&](Id id, TypeId ty, const void*) { seen.insert({id.v, ty}); });
    CHECK(seen.size() == 2);
    CHECK(seen.count({a.v, w->type<t::Pos>()}) == 1);
    CHECK(seen.count({b.v, w->type<t::Vel>()}) == 1);
    seen.clear();
    s.drain_changes([&](Id id, TypeId ty, const void*) { seen.insert({id.v, ty}); });
    CHECK(seen.empty());
}

INDEX_CASE("hierarchy: links, cycles, and deleting a parent orphans its children") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id root = w->create();
    Id a = w->create(root), b = w->create(root), a1 = w->create(a);
    CHECK(w->parent(a1) == a);
    CHECK(!w->set_parent(root, a1));
    std::vector<Id> kids;
    w->children(root, [&](Id c) { kids.push_back(c); });
    CHECK(kids.size() == 2);
    w->destroy(a);
    CHECK(w->alive(a1));
    CHECK(!w->parent(a1));
    w->set_parent(a1, b);
    w->destroy(root);
    CHECK(w->alive(b));
    CHECK(!w->parent(b));
    CHECK(w->parent(a1) == b);
}

INDEX_CASE("copy: a subtree with fresh ids and remapped internal references") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id outside = w->create();
    Id root = w->create();
    Id x = w->create(root), y = w->create(root);
    w->set(root, t::Pos{5, 6});
    w->set(x, t::Link{y, {outside, root}});
    w->set(y, t::Selected{7});
    w->set(y, ElementRef{0, x});
    w->set(root, ElementRef{9, x});
    Id c = w->copy(root, Id{});
    REQUIRE(w->alive(c));
    CHECK(w->get<t::Pos>(c)->x == 5);
    std::vector<Id> kids;
    w->children(c, [&](Id k) { kids.push_back(k); });
    REQUIRE(kids.size() == 2);
    Id cx, cy;
    for (Id k : kids) (w->has<t::Link>(k) ? cx : cy) = k;
    REQUIRE(cx);
    const t::Link* l = w->get<t::Link>(cx);
    CHECK(l->target == cy);
    CHECK(l->more[0] == outside);
    CHECK(l->more[1] == c);
    CHECK(w->get<t::Selected>(cy)->by == 7);
    CHECK(w->get<ElementRef>(cy)->id == cx);
    CHECK(w->get<ElementRef>(c)->board == 9);
    CHECK(w->get<ElementRef>(c)->id == x);
}

TEST_CASE("id table: inserts and erases agree with a reference map while it grows, shrinks and moves") {
    Arena* a = Arena::create_private(size_t(1) << 30);
    IdRuns t;
    uint32_t no_places = 0;
    t.start(a, &no_places);
    std::map<uint64_t, uint32_t> ref;
    std::vector<uint64_t> dead;
    std::mt19937_64 rng(5);
    auto at = [](uint32_t n) { return reinterpret_cast<uint32_t*>(uintptr_t(n) * alignof(uint32_t)); };
    auto finds = [&](uint64_t key, uint32_t n) { return t.find(key).places == at(n) && t.find(key).run == n; };
    auto finds_nothing = [&](uint64_t key) { return t.find(key).places == &no_places && !t.find(key).run; };
    uint64_t next = 1;
    size_t checked_mid_resize = 0;
    for (int round = 0; round < 400000; ++round) {
        bool grow = (round / 50000) % 2 == 0;
        if (ref.empty() || rng() % 100 < (grow ? 70u : 25u)) {
            uint64_t key = Id(uint16_t(rng() % 4), next++).v;
            if (!dead.empty() && rng() % 3 == 0) {
                key = dead.back();
                dead.pop_back();
            }
            t.insert(a, key, at(uint32_t(next)), uint32_t(next));
            ref[key] = uint32_t(next);
        } else {
            auto it = ref.lower_bound(rng());
            if (it == ref.end()) it = ref.begin();
            t.erase(a, it->first);
            dead.push_back(it->first);
            ref.erase(it);
        }
        REQUIRE(t.used * 2 <= t.cap);
        if (t.old && round % 101 == 0) {
            ++checked_mid_resize;
            for (auto [k, v] : ref) REQUIRE(finds(k, v));
            for (size_t i = 0; i < dead.size(); i += 5) REQUIRE(finds_nothing(dead[i]));
        }
        if (round % 997 == 0) {
            REQUIRE(t.live == ref.size());
            for (auto [k, v] : ref) REQUIRE(finds(k, v));
            REQUIRE(finds_nothing(Id(0, next + 5).v));
            REQUIRE(t.bytes() <= std::max<size_t>(64, ref.size() * 8 + 64) * 4 * sizeof(IdRuns::Entry) + (size_t(1) << 20));
        }
    }
    CHECK(checked_mid_resize > 10);
    Arena::destroy(a);
}

TEST_CASE("id table: the first runs of many devices stand in buckets of their own, and so do one device's runs") {
    auto bucket = [](uint16_t device, uint64_t run) { return IdEntry::hash(IdRuns::key(Id(device, run * kRunSlots + 5))) & (IdRuns::kMinCap - 1); };
    std::set<uint64_t> devices, runs;
    for (uint16_t k = 0; k < IdRuns::kMinCap / 4; ++k) {
        devices.insert(bucket(k, 0));
        runs.insert(bucket(3, k));
    }
    CHECK(devices.size() == IdRuns::kMinCap / 4);
    CHECK(runs.size() == IdRuns::kMinCap / 4);
}

TEST_CASE("arena: ranges come from the top, commit when written, are reused by size and leave the heap its room") {
    Arena* a = Arena::create_private(size_t(1) << 30);
    auto* p = static_cast<std::byte*>(a->reserve_range(size_t(3) << 20));
    REQUIRE(p);
    CHECK(Arena::range_size(size_t(3) << 20) == size_t(4) << 20);
    CHECK(uintptr_t(p) % (size_t(2) << 20) == 0);
    CHECK(a->range_bytes() == size_t(4) << 20);
    p[0] = std::byte{1};
    p[(size_t(4) << 20) - 1] = std::byte{2};
    auto* q = static_cast<std::byte*>(a->reserve_range(size_t(4) << 20));
    REQUIRE(q);
    CHECK(q + (size_t(4) << 20) <= p);
    a->release_range(p, size_t(3) << 20);
    CHECK(a->reserve_range(size_t(4) << 20) == p);
    size_t ranges = 0;
    while (a->reserve_range(size_t(64) << 20)) ++ranges;
    CHECK(ranges >= 4);
    CHECK(a->range_bytes() <= size_t(512) << 20);
    void* heap = a->alloc(size_t(256) << 20);
    CHECK(heap);
    CHECK(a->check());
    Arena::destroy(a);
}

TEST_CASE("tables: a large column grows in place in its range; pools too; values survive every move") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    std::vector<Id> ids;
    const void* moved_at = nullptr;
    for (int i = 0; i < 200000; ++i) {
        ids.push_back(w->create());
        w->set(ids.back(), t::Pos{float(i), float(-i)});
        if (i % 2 == 0) w->set(ids.back(), t::Selected{uint32_t(i)});
        if (i == 100000) moved_at = w->get<t::Pos>(ids[0]);
    }
    CHECK(w->get<t::Pos>(ids[0]) == moved_at);
    const auto l = s.loc(ids[0]);
    const Table& tb = s.tables[l->table];
    CHECK(tb.cols[s.col_index[size_t(l->table) * s.stride + w->type<t::Pos>()]].reserved > 0);
    CHECK(tb.ids_reserved > 0);
    CHECK(s.pools[size_t(s.meta[w->type<t::Selected>()].pool)].data_reserved > 0);
    CHECK(s.arena->range_bytes() > 0);
    for (int i = 0; i < 200000; ++i) {
        REQUIRE(w->get<t::Pos>(ids[size_t(i)])->y == float(-i));
        if (i % 2 == 0) REQUIRE(w->get<t::Selected>(ids[size_t(i)])->by == uint32_t(i));
    }
}

TEST_CASE("tables: an array that outgrows its range moves to a larger one, and to the heap when no address is left") {
    Arena* a = Arena::create_private(size_t(32) << 20);
    Store* s = Store::create(a, 0);
    uint64_t reserved = 0;
    std::byte* p = nullptr;
    size_t used = 0;
    bool was_range = false, back_in_heap = false;
    for (size_t need = 4096; need <= (size_t(10) << 20); need += need / 2) {
        p = static_cast<std::byte*>(s->grow_array(p, reserved, used, need, 64));
        for (size_t i = used; i < need; ++i) p[i] = std::byte(i * 7);
        used = need;
        was_range |= reserved != 0;
        back_in_heap |= was_range && reserved == 0;
        for (size_t i = 0; i < used; i += 4093) REQUIRE(p[i] == std::byte(i * 7));
    }
    CHECK(was_range);
    CHECK(back_in_heap);
    CHECK(a->check());
    Arena::destroy(a);
}

TEST_CASE("records: runs of slots are recycled, a slot is its entity's for as long as it lives, the id table follows the live runs") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    std::vector<Id> ids;
    for (int i = 0; i < 20000; ++i) ids.push_back(w->create());
    s.drain_log([](const StructOp&) {});
    const uint32_t early = s.slot_of(ids[10]);
    const uint64_t newest = ids.back().counter();
    for (int i = 0; i < 40000; ++i) w->destroy(w->create());
    CHECK(s.slot_of(ids[10]) == early);
    CHECK(s.runs.n <= 20000 / kRunSlots + 4);
    Apart apart;
    for (int i = 0; i < 2000; ++i) ids.push_back(apart(*w));
    size_t full = s.id_table.bytes();
    for (Id e : ids) w->destroy(e);
    s.drain_log([](const StructOp&) {});
    CHECK(s.id_table.live == 0);
    CHECK(s.id_table.bytes() < full);
    for (int i = 0; i < 2000; ++i) w->destroy(w->create());
    CHECK(s.id_table.bytes() <= 64 * sizeof(IdRuns::Entry));
    CHECK(!s.alive(Id{}));
    CHECK(!w->alive(ids[10]));
    CHECK(!w->alive(ids.back()));
    Id late(0, ids[5].counter());
    CHECK(s.create_with_id(late));
    CHECK(w->alive(late));
    CHECK(w->create().counter() > newest);
}

TEST_CASE("records: scattered ids from many devices, and sparse membership by slot") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    TypeId pos = w->type<t::Pos>(), sel = w->type<t::Selected>();
    size_t before = held_bytes(s);
    std::vector<Id> ids;
    for (uint16_t d = 1; d <= 40; ++d)
        for (uint64_t k = 1; k <= 50; ++k) ids.push_back(Id(d, k * 1000003ull * d));
    for (Id id : ids) {
        REQUIRE(s.create_with_id(id, id == ids[0] ? Id{} : ids[0]));
        t::Pos p{float(id.counter() % 97), 1};
        t::Selected by{uint32_t(id.device())};
        s.add(id, pos, &p);
        s.add(id, sel, &by);
    }
    s.drain_log([](const StructOp&) {});
    s.drain_changes([](Id, TypeId, const void*) {});
    // Each of these ids has a run to itself: 4 KB of places and 4 KB of memberships beside the 1 MB.
    constexpr size_t kAllowedPerRun = 8192;
    CHECK(held_bytes(s) - before < (size_t(1) << 20) + ids.size() * kAllowedPerRun);
    for (Id id : ids) {
        REQUIRE(w->alive(id));
        CHECK(w->get<t::Pos>(id)->x == float(id.counter() % 97));
        CHECK(w->get<t::Selected>(id)->by == id.device());
    }
    size_t kids = 0;
    for (Handle c : s.kids(ids[0])) {
        CHECK(s.parent(c) == ids[0]);
        ++kids;
    }
    CHECK(kids == ids.size() - 1);

    const Id gone = ids[1];
    const uint32_t run = slot_run(s, gone);
    s.destroy(gone);
    Id fresh(77, 1);
    REQUIRE(s.create_with_id(fresh));
    CHECK(slot_run(s, fresh) == run);
    CHECK(!s.alive(gone));
    CHECK(!s.get(gone, pos));

    for (size_t i = 2; i < ids.size(); i += 2) s.destroy(ids[i]);
    for (size_t i = 2; i < ids.size(); ++i) {
        CHECK(w->alive(ids[i]) == (i % 2 == 1));
        CHECK(w->has<t::Selected>(ids[i]) == (i % 2 == 1));
    }
    for (size_t i = 3; i < ids.size(); i += 2) s.destroy(ids[i]);
    s.destroy(ids[0]);
    s.destroy(fresh);
    CHECK(s.id_table.live == 0);
    CHECK(s.pools[size_t(s.meta[sel].pool)].count == 0);
}

INDEX_CASE("sparse: an entity with more sparse components than its place counts keeps, copies and loses every one") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    std::vector<TypeId> types;
    for (uint32_t i = 0; i < 10; ++i) types.push_back(w->component(describe<uint32_t>("t::Many" + std::to_string(i), Storage::Sparse)));
    const Id e = w->create(), bare = w->create();
    CHECK(!s.may_have_sparse(e));
    for (uint32_t i = 0; i < types.size(); ++i) s.add(e, types[i], &i);
    const Id twin = w->copy(e);
    for (uint32_t i = 0; i < types.size(); ++i)
        for (Id x : {e, twin}) {
            REQUIRE(s.has(x, types[i]));
            CHECK(*static_cast<const uint32_t*>(s.get(x, types[i])) == i);
        }
    for (uint32_t i = 0; i + 1 < types.size(); ++i) s.remove(e, types[i]);
    for (uint32_t i = 0; i < types.size(); ++i) CHECK(s.has(e, types[i]) == (i + 1 == types.size()));
    CHECK(s.may_have_sparse(e));
    w->destroy(e);
    w->destroy(twin);
    for (TypeId t : types) CHECK(s.pools[size_t(s.meta[t].pool)].count == 0);
    for (TypeId t : {types[0], types[1]}) s.add(bare, t, nullptr);
    for (TypeId t : {types[0], types[1]}) s.remove(bare, t);
    CHECK(!s.may_have_sparse(bare));
}

INDEX_CASE("seats: one found once reads and changes its entity wherever its row goes, and has nothing once the entity is gone") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    const TypeId pos = w->type<t::Pos>(), vel = w->type<t::Vel>(), sel = w->type<t::Selected>();
    const Id parent = w->create(), first = w->create(), e = w->create(parent), kid = w->create(e);
    for (Id x : {parent, first, e}) w->set(x, t::Pos{float(x.counter()), 0});
    w->set(first, t::Vel{1, 2});
    const Store::Seat seat = s.seat_of(e);
    auto x_of = [&] { return s.get(seat, pos) ? static_cast<const t::Pos*>(s.get(seat, pos))->x : -1; };
    CHECK(x_of() == float(e.counter()));

    const t::Vel v{3, 4};
    s.add(e, seat, vel, &v);
    REQUIRE(w->has<t::Vel>(e));
    CHECK(w->get<t::Vel>(e)->y == 4);
    CHECK(s.get(seat, vel) == s.get(e, vel));
    CHECK(x_of() == float(e.counter()));
    // The row of e takes the one its neighbour leaves.
    w->destroy(first);
    CHECK(s.get(seat, vel) == s.get(e, vel));
    CHECK(x_of() == float(e.counter()));

    const t::Selected by{7};
    CHECK(!s.get(seat, sel));
    s.add(e, seat, sel, &by);
    REQUIRE(w->has<t::Selected>(e));
    CHECK(s.get(seat, sel) == s.get(e, sel));
    s.remove(e, seat, sel);
    s.remove(e, seat, vel);
    CHECK(!w->has<t::Selected>(e));
    CHECK(!w->has<t::Vel>(e));
    CHECK(x_of() == float(e.counter()));

    CHECK(s.parent(seat) == parent);
    REQUIRE(s.kids(seat).size() == 1);
    CHECK((*s.kids(seat).begin()).id == kid);
    w->destroy(e);
    const Store::Seat gone = s.seat_of(e);
    CHECK(!s.get(gone, pos));
    CHECK(!s.parent(gone));
    CHECK(s.kids(gone).empty());
}

INDEX_CASE("ids: one nobody made, a deleted one and one of another machine are not there, also beside live ones") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    const TypeId pos = w->type<t::Pos>(), sel = w->type<t::Selected>();
    const Id parent = w->create(), gone = w->create(parent), last = w->create(parent);
    for (Id e : {parent, gone, last}) {
        w->set(e, t::Pos{1, 2});
        w->set(e, t::Selected{3});
    }
    w->destroy(gone);
    s.drain_log([](const StructOp&) {});
    s.drain_changes([](Id, TypeId, const void*) {});
    const Id unknown(0, last.counter() + 1), far(0, last.counter() + 10 * kRunSlots), elsewhere(5, last.counter());
    for (Id e : {gone, unknown, far, elsewhere, Id{}}) {
        CAPTURE(e.v);
        CHECK(!w->alive(e));
        CHECK(!s.slot_of(e));
        CHECK(!s.loc(e));
        CHECK(w->parent(e) == Id{});
        CHECK(w->kids(e).empty());
        for (TypeId t : {pos, sel}) {
            CHECK(!s.get(e, t));
            CHECK(!s.has(e, t));
            s.mark(e, t);
            s.remove(e, t);
        }
        CHECK(!w->set(e, t::Pos{5, 6}));
        CHECK(!w->set_parent(e, parent));
        s.destroy(e);
    }
    CHECK(!w->set_parent(last, gone));
    CHECK(s.log.n == 0);
    size_t changes = 0;
    s.drain_changes([&](Id, TypeId, const void*) { ++changes; });
    CHECK(changes == 0);
    CHECK(w->kids(parent).size() == 1);
    CHECK(w->get<t::Pos>(last)->y == 2);
    CHECK(w->get<t::Selected>(last)->by == 3);
}

INDEX_CASE("changes: collecting a few changes among many rows finds exactly those") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    std::vector<Id> ids;
    for (int i = 0; i < 100000; ++i) {
        ids.push_back(w->create());
        w->set(ids.back(), t::Pos{float(i), 0});
    }
    s.drain_changes([](Id, TypeId, const void*) {});
    for (int i : {3, 70000, 99999}) w->write<t::Pos>(ids[size_t(i)])->x = -1;
    std::set<uint64_t> seen;
    s.drain_changes([&](Id id, TypeId, const void*) { seen.insert(id.v); });
    CHECK(seen == std::set<uint64_t>{ids[3].v, ids[70000].v, ids[99999].v});
    seen.clear();
    s.drain_changes([&](Id id, TypeId, const void*) { seen.insert(id.v); });
    CHECK(seen.empty());
}

INDEX_CASE("types: a new layout under a used name converts existing values by field name") {
    struct PosV1 {
        float x, y;
    };
    auto w = make_world(0, size_t(1) << 30, ix);
    TypeDesc v1;
    v1.name = "t::Shape";
    v1.size = 8;
    v1.align = 4;
    v1.fields = {{"x", 0, 4, 1, Scalar::F32}, {"y", 4, 4, 1, Scalar::F32}};
    TypeId a = w->component(v1);
    Id e = w->create();
    PosV1 val{3, 4};
    w->store().add(e, a, &val);
    TypeDesc v2;
    v2.name = "t::Shape";
    v2.size = 16;
    v2.align = 8;
    v2.fields = {{"y", 0, 8, 1, Scalar::F64}, {"z", 8, 4, 1, Scalar::F32}};
    double defaults_y = 0;
    float defaults_z = 9;
    v2.defaults.resize(16);
    std::memcpy(v2.defaults.data(), &defaults_y, 8);
    std::memcpy(v2.defaults.data() + 8, &defaults_z, 4);
    TypeId b = w->component(v2);
    REQUIRE(b != a);
    CHECK(w->store().type(b).version == 2);
    CHECK(!w->store().has(e, a));
    REQUIRE(w->store().has(e, b));
    double y;
    float z;
    std::memcpy(&y, w->store().get(e, b), 8);
    std::memcpy(&z, static_cast<const std::byte*>(w->store().get(e, b)) + 8, 4);
    CHECK(y == 4);
    CHECK(z == 9);

    TypeDesc bad;
    bad.name = "t::Shape";
    bad.size = 8;
    bad.align = 8;
    bad.fields = {{"y", 0, 8, 1, Scalar::Id}};
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    CHECK(w->component(bad) == kNoType);
    CHECK(errors.size() == 1);
    CHECK(w->store().has(e, b));
    CHECK(w->store().find_type("t::Shape") == b);
    CHECK(w->store().type(b).next_version == kNoType);
    CHECK(w->component(bad) == kNoType);
    CHECK(w->store().find_type("t::Shape") == b);
    CHECK(errors.size() == 2);

    auto follower = World::create(0, size_t(1) << 30);
    follower->follow_registry(true);
    follower->store().wire_mapped = true;
    follower->on_error = [&](const std::string& m) { errors.push_back(m); };
    CHECK(unbound(follower->type<t::Pos>()));
    Id f = follower->create();
    follower->set(f, t::Pos{1, 2});
    CHECK(!follower->get<t::Pos>(f));
    CHECK(errors.size() == 3);
    TypeId pos = follower->store().register_type(describe<t::Pos>());
    follower->store().map_wire(pos, 7);
    CHECK(unbound(follower->type<t::Pos>()));
    follower->rebind_types();
    CHECK(follower->type<t::Pos>() == pos);
    follower->set(f, t::Pos{1, 2});
    CHECK(follower->get<t::Pos>(f)->y == 2);
    CHECK(follower->store().to_wire(pos) == 7);
    CHECK(follower->store().from_wire(7) == pos);
}

INDEX_CASE("model check: random operations agree with a reference model") {
    auto w = make_world(0, size_t(2) << 30, ix);
    Store& s = w->store();
    std::mt19937_64 rng(42);
    struct Ref {
        std::map<TypeId, std::vector<uint8_t>> comps;
        Id parent;
    };
    std::map<uint64_t, Ref> ref;
    std::vector<Id> ids;
    std::vector<Handle> dead;
    std::vector<TypeId> types = {w->type<t::Pos>(), w->type<t::Vel>(), w->type<t::Mass>(), w->type<t::Selected>(),
                                 w->type<t::Frozen>(), w->type<t::Big>()};
    for (int round = 0; round < 60000; ++round) {
        int op = int(rng() % 12);
        if (op < 3 || ids.empty()) {
            Id parent = !ids.empty() && rng() % 3 == 0 ? ids[rng() % ids.size()] : Id{};
            Id e = w->create(parent);
            ids.push_back(e);
            ref[e.v] = Ref{{}, parent};
        } else if (op == 3) {
            size_t i = rng() % ids.size();
            Id e = ids[i];
            dead.push_back(e);
            s.destroy(e);
            for (auto& [k, r] : ref)
                if (r.parent == e) r.parent = Id{};
            ref.erase(e.v);
            ids[i] = ids.back();
            ids.pop_back();
        } else if (op < 9) {
            Id e = ids[rng() % ids.size()];
            TypeId ty = types[rng() % types.size()];
            uint32_t size = s.meta[ty].size;
            std::vector<uint8_t> v(size);
            for (auto& b : v) b = uint8_t(rng());
            w->set_raw(e, ty, v.data());
            ref[e.v].comps[ty] = v;
        } else if (op < 11) {
            Id e = ids[rng() % ids.size()];
            TypeId ty = types[rng() % types.size()];
            w->remove_raw(e, ty);
            ref[e.v].comps.erase(ty);
        } else {
            Id e = ids[rng() % ids.size()];
            Id p = ids[rng() % ids.size()];
            if (w->set_parent(e, p)) ref[e.v].parent = p;
        }
        if (round % 5000 == 0 || round == 59999) {
            REQUIRE(s.live_entities() == ref.size());
            std::map<uint64_t, uint32_t> runs;
            for (auto& [raw, r] : ref) ++runs[id_run(Id{raw})];
            REQUIRE(s.id_table.live == runs.size());
            for (auto& [run, live] : runs) REQUIRE(s.runs[s.id_table.find(IdRuns::key(Id{run * kRunSlots})).run].live == live);
            std::map<uint64_t, std::set<uint64_t>> kids_of;
            for (auto& [raw, r] : ref)
                if (r.parent) kids_of[r.parent.v].insert(raw);
            for (auto& [raw, r] : ref) {
                std::set<uint64_t> got;
                for (Handle c : s.kids(Id{raw})) got.insert(c.id.v);
                REQUIRE(got == kids_of[raw]);
            }
            for (Handle h : dead) {
                REQUIRE(!s.alive(h.id));
                REQUIRE(!s.alive(h));
                for (TypeId ty : types) REQUIRE(!s.get(h, ty));
            }
            for (auto& [raw, r] : ref) {
                Id e{raw};
                REQUIRE(w->alive(e));
                REQUIRE(w->parent(e) == r.parent);
                for (TypeId ty : types) {
                    const void* p = s.get(e, ty);
                    auto it = r.comps.find(ty);
                    REQUIRE((p != nullptr) == (it != r.comps.end()));
                    if (p && !it->second.empty()) REQUIRE(std::memcmp(p, it->second.data(), it->second.size()) == 0);
                }
            }
            REQUIRE(s.arena->check());
        }
    }
}

INDEX_CASE("types: a version chain survives being rebuilt from type definitions; an older layout is not bound again") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    TypeDesc v1;
    v1.name = "t::Chain";
    v1.size = 4;
    v1.align = 4;
    v1.fields = {{"a", 0, 4, 1, Scalar::F32}};
    TypeDesc v2 = v1;
    v2.size = 8;
    v2.fields.push_back({"b", 4, 4, 1, Scalar::F32});
    TypeId a = w->component(v1), b = w->component(v2);
    REQUIRE(w->store().type(a).next_version == b);

    Writer defs;
    for (TypeId t = 0; t < w->store().type_count(); ++t) sync::write_typedef(w->store(), t, defs);
    auto rebuilt = make_world(0, size_t(1) << 30, ix);
    Reader r(defs.buf());
    for (TypeId t = 0; t < w->store().type_count(); ++t) {
        TypeId wire;
        TypeDesc d = sync::read_typedef(r, wire);
        CHECK(rebuilt->store().register_type(d) == wire);
    }
    CHECK(rebuilt->store().type(a).next_version == b);
    CHECK(rebuilt->store().find_type("t::Chain") == b);

    CHECK(w->component(v1) == kNoType);
    CHECK(errors.size() == 1);
    CHECK(w->store().find_type("t::Chain") == b);
}

INDEX_CASE("types: converting between integer and float fields keeps integers exact and saturates") {
    auto w = make_world(0, size_t(1) << 30, ix);
    TypeDesc from;
    from.name = "t::Nums";
    from.size = 24;
    from.align = 8;
    from.fields = {{"big", 0, 8, 1, Scalar::U64}, {"neg", 8, 8, 1, Scalar::I64}, {"nan", 16, 8, 1, Scalar::F64}};
    TypeId a = w->component(from);
    Id e = w->create();
    struct {
        uint64_t big = (uint64_t(1) << 60) + 3;
        int64_t neg = -5;
        double nan = std::nan("");
    } v;
    w->store().add(e, a, &v);
    TypeDesc to;
    to.name = "t::Nums";
    to.size = 24;
    to.align = 8;
    to.fields = {{"big", 0, 8, 1, Scalar::I64}, {"neg", 8, 4, 1, Scalar::U32}, {"nan", 12, 4, 1, Scalar::I32}, {"wide", 16, 8, 1, Scalar::U64}};
    TypeId b = w->component(to);
    REQUIRE(w->store().has(e, b));
    auto* out = static_cast<const std::byte*>(w->store().get(e, b));
    int64_t big;
    uint32_t neg;
    int32_t nan;
    std::memcpy(&big, out, 8);
    std::memcpy(&neg, out + 8, 4);
    std::memcpy(&nan, out + 12, 4);
    CHECK(big == (int64_t(1) << 60) + 3);
    CHECK(neg == 0);
    CHECK(nan == 0);
}

TEST_CASE("hierarchy: a kids range kept past a change ends instead of yielding other elements") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    Apart apart;
    Id p = w->create();
    Id a = apart(*w, p), b = apart(*w, p);
    Kids ks = s.kids(p);
    CHECK(ks.size() == 2);
    uint32_t bslot = s.slot_of(b);
    w->destroy(b);
    Id c = apart(*w);
    CHECK(s.slot_of(c) == bslot);
    size_t seen = 0;
    for (Handle h : ks) {
        CHECK(h.id != c);
        ++seen;
    }
    CHECK(seen == 0);
    CHECK(ks.empty());
    Kids again = s.kids(p);
    REQUIRE(again.size() == 1);
    CHECK((*again.begin()).id == a);
    for (Handle h : again) {
        for (int i = 0; i < 70; ++i) w->create(p);
        CHECK(h.id == a);
    }
}

TEST_CASE("hierarchy: children() visits each child once when the callback deletes or moves siblings") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    Id p = w->create(), q = w->create();
    std::vector<Id> kids;
    for (int i = 0; i < 6; ++i) kids.push_back(w->create(p));
    std::map<uint64_t, int> visits;
    s.children(p, [&](Handle c) {
        ++visits[c.id.v];
        CHECK(s.parent(c) == p);
        if (c.id == kids[5]) {
            s.destroy(kids[1]);
            s.set_parent(kids[2], q);
            w->create(p);
        }
    });
    auto count = [&](Id k) { return visits.count(k.v) ? visits[k.v] : 0; };
    CHECK(count(kids[5]) == 1);
    CHECK(count(kids[1]) == 0);
    CHECK(count(kids[2]) == 0);
    for (int i : {0, 3, 4}) CHECK(count(kids[size_t(i)]) == 1);
    CHECK(visits.size() == 4);
}

TEST_CASE("hierarchy: children() stops when the callback deletes the parent, even when its slot is reused") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    Apart apart;
    Id p = apart(*w);
    for (int i = 0; i < 4; ++i) w->create(p);
    uint32_t pslot = s.slot_of(p);
    int seen = 0;
    Id q;
    s.children(p, [&](Handle) {
        if (++seen > 1) return;
        s.destroy(p);
        q = apart(*w);
        for (int i = 0; i < 3; ++i) w->create(q);
    });
    CHECK(s.slot_of(q) == pslot);
    CHECK(seen == 1);
}

#if defined(__linux__)
TEST_CASE("arena: a shared arena attached again at its fixed address finds its heap and its ranges") {
    void* addr = reinterpret_cast<void*>(uintptr_t(0x7d0000000000));
    size_t reserve = size_t(256) << 20;
    int fd = -1;
    Arena* a = Arena::create_shared(reserve, addr, &fd);
    auto* heap = static_cast<uint64_t*>(a->alloc(64));
    *heap = 42;
    auto* range = static_cast<uint64_t*>(a->reserve_range(size_t(3) << 20));
    REQUIRE(range);
    range[100000] = 7;
    a->root = heap;
    Arena::destroy(a);
    Arena* b = Arena::attach(fd, addr, reserve);
    REQUIRE(b == addr);
    CHECK(b->root == heap);
    CHECK(*static_cast<uint64_t*>(b->root) == 42);
    CHECK(range[100000] == 7);
    CHECK(b->range_bytes() == size_t(4) << 20);
    CHECK(b->reserve_range(size_t(1) << 20));
    CHECK(b->check());
    Arena::destroy(b);
    close(fd);
}
#endif

INDEX_CASE("hierarchy: deleting children while visiting them is safe however the index moves") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id parent = w->create();
    std::vector<Id> extra;
    for (int i = 0; i < 2000; ++i) extra.push_back(w->create());
    for (int i = 0; i < 2000; ++i) w->create(parent);
    for (Id e : extra) w->destroy(e);
    size_t seen = 0;
    w->store().children(parent, [&](Id c) {
        ++seen;
        w->store().destroy(c);
    });
    CHECK(seen == 2000);
    CHECK(w->store().kids(parent).empty());
    CHECK(w->alive(parent));
}
