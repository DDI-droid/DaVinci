#include <doctest/doctest.h>

#include "index_cases.hpp"

#include <map>
#include <set>
#include <string>

#include "davinci/framework.hpp"
#include "test_components.hpp"

using namespace dv;

INDEX_CASE("query: table and sparse components, exclusions") {
    auto w = make_world(0, size_t(1) << 30, ix);
    for (int i = 0; i < 100; ++i) {
        Id e = w->create();
        w->set(e, t::Pos{float(i), 0});
        if (i % 2 == 0) w->set(e, t::Vel{1, 0});
        if (i % 10 == 0) w->set(e, t::Selected{uint32_t(i)});
        if (i % 4 == 0) w->add<t::Frozen>(e);
    }
    CHECK(w->query<t::Pos>().count() == 100);
    CHECK(w->query<t::Pos, const t::Vel>().count() == 50);
    CHECK(w->query<t::Pos, t::Selected>().count() == 10);
    CHECK(w->query<t::Selected>().count() == 10);
    auto q = w->query<t::Pos, const t::Vel>();
    q.without<t::Frozen>();
    CHECK(q.count() == 25);
    int n = 0;
    q.each([&](Id, t::Pos& p, const t::Vel& v) {
        p.x += v.x;
        ++n;
    });
    CHECK(n == 25);
    float sum = 0;
    w->query<const t::Selected>().each([&](Id, const t::Selected& s) { sum += float(s.by); });
    CHECK(sum == 0 + 10 + 20 + 30 + 40 + 50 + 60 + 70 + 80 + 90);
}

INDEX_CASE("query: results name their element, which is found as long as it lives and never again") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<Id> ids;
    // Enough for two runs of ids.
    for (uint32_t i = 0; i < kRunSlots + 300; ++i) {
        ids.push_back(w->create());
        w->set(ids.back(), t::Pos{float(i), 0});
        if (i % 3 == 0) w->set(ids.back(), t::Selected{uint32_t(i)});
    }
    std::vector<Handle> seen;
    w->query<const t::Pos>().each([&](Handle h, const t::Pos& p) {
        CHECK(w->get<t::Pos>(h) == &p);
        seen.push_back(h);
    });
    REQUIRE(seen.size() == ids.size());
    size_t sparse = 0;
    w->query<const t::Selected>().each([&](Handle h, const t::Selected& s) {
        CHECK(w->get<t::Selected>(h) == &s);
        ++sparse;
    });
    CHECK(sparse == (ids.size() + 2) / 3);
    // The first run of slots empties, then serves other ids.
    const Store& s = w->store();
    uint32_t run = run_of(s, seen[0]);
    std::erase_if(ids, [&](Id e) { return run_of(s, e) == run && w->destroy(e); });
    CHECK(!w->alive(seen[0]));
    Apart apart;
    Id fresh = apart(*w);
    CHECK(run_of(s, fresh) == run);
    w->set(fresh, t::Pos{-1, 0});
    CHECK(!w->alive(seen[0]));
    CHECK(!w->get<t::Pos>(seen[0]));
    CHECK(w->alive(seen.back()));
}

INDEX_CASE("handles: still find their elements after structural changes deferred during a query") {
    auto w = make_world(0, size_t(1) << 30, ix);
    for (int i = 0; i < 120; ++i) w->set(w->create(), t::Pos{float(i), 0});
    std::vector<Handle> keep, gone;
    std::vector<Id> made;
    int i = 0;
    w->query<const t::Pos>().each([&](Handle h, const t::Pos&) {
        if (i % 3 == 0) {
            w->destroy(h);
            gone.push_back(h);
        } else {
            w->set(h, t::Vel{1, 2});
            keep.push_back(h);
        }
        if (i % 4 == 0) made.push_back(w->create());
        ++i;
    });
    REQUIRE(!keep.empty());
    for (Handle h : keep) {
        REQUIRE(w->alive(h));
        CHECK(w->get<t::Vel>(h)->y == 2);
    }
    for (Handle h : gone) {
        CHECK(!w->alive(h));
        CHECK(!w->get<t::Pos>(h));
    }
    for (Id e : made) CHECK(w->alive(e));
}

INDEX_CASE("query: each marks writable columns, each_tracked marks only what is written") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    std::vector<Id> ids;
    for (int i = 0; i < 200; ++i) {
        Id e = w->create();
        w->set(e, t::Pos{float(i), 0});
        w->set(e, t::Vel{0, 0});
        ids.push_back(e);
    }
    s.drain_changes([](Id, TypeId, const void*) {});
    size_t n = 0;
    w->query<t::Pos, const t::Vel>().each([](Id, t::Pos&, const t::Vel&) {});
    s.drain_changes([&](Id, TypeId ty, const void*) { n += ty == w->type<t::Pos>(); });
    CHECK(n == 200);
    n = 0;
    w->query<t::Pos, const t::Vel>().each_tracked([](Id, Mut<t::Pos> p, const t::Vel&) {
        if (int(p.get().x) % 50 == 0) p->y = 1;
    });
    std::set<uint64_t> changed;
    s.drain_changes([&](Id id, TypeId, const void*) { changed.insert(id.v); });
    CHECK(changed.size() == 4);
    CHECK(changed.count(ids[50].v) == 1);
}

INDEX_CASE("query: structural changes inside iteration are deferred and applied after") {
    auto w = make_world(0, size_t(1) << 30, ix);
    for (int i = 0; i < 50; ++i) w->set(w->create(), t::Pos{float(i), 0});
    std::vector<Id> spawned;
    w->query<const t::Pos>().each([&](Id e, const t::Pos& p) {
        if (int(p.x) % 10 == 0) {
            Id c = w->create(e);
            w->set(c, t::Vel{p.x, 0});
            spawned.push_back(c);
        }
        if (int(p.x) == 3) w->destroy(e);
        if (int(p.x) == 4) w->set(e, t::Mass{2});
    });
    CHECK(spawned.size() == 5);
    for (Id c : spawned) {
        REQUIRE(w->alive(c));
        CHECK(w->has<t::Vel>(c));
        CHECK(w->parent(c));
    }
    CHECK(w->query<t::Pos>().count() == 49);
    CHECK(w->query<t::Mass>().count() == 1);
}

namespace {
template <class... Xs> struct Without {};
template <class T> using TrackedArg = std::conditional_t<std::is_const_v<T>, T&, Mut<T>>;
using Marks = std::vector<std::pair<Id, TypeId>>;

// What changed since the last call, sorted.
Marks take_marks(World& w) {
    Marks out;
    w.store().drain_changes([&](Id id, TypeId t, const void*) { out.push_back({id, t}); });
    std::sort(out.begin(), out.end());
    return out;
}

// Entities over several tables, one with more rows than a summary word covers, some deleted so rows and pool entries moved.
std::unique_ptr<World> mixed_world(Slots ix) {
    auto w = make_world(0, size_t(1) << 30, ix);
    w->component<t::Mass>(Storage::Sparse);
    std::vector<Id> ids;
    for (int i = 0; i < 15000; ++i) {
        Id e = w->create();
        if (i % 7) w->set(e, t::Pos{float(i), 0});
        if (i % 2) w->set(e, t::Vel{1, 2});
        if (i % 5 == 0) w->add<t::Frozen>(e);
        if (i % 3 == 0) w->set(e, t::Selected{uint32_t(i)});
        if (i % 4 == 0) w->set(e, t::Mass{double(i)});
        ids.push_back(e);
    }
    for (size_t i = 0; i < ids.size(); i += 11) w->destroy(ids[i]);
    return w;
}

// What a query should visit, in order: every table's rows, or the smallest pool's owners when all it names is sparse.
template <class... Ts, class... Xs> std::vector<Id> matching(World& w, Without<Xs...>) {
    Store& s = w.store();
    const Pool* smallest = nullptr;
    bool in_tables = false;
    for (TypeId t : {w.type<std::remove_const_t<Ts>>()...}) {
        if (s.meta[t].pool < 0) {
            in_tables = true;
            continue;
        }
        const Pool& p = s.pools[size_t(s.meta[t].pool)];
        if (!smallest || p.count < smallest->count) smallest = &p;
    }
    std::vector<Id> out;
    if (in_tables)
        for (size_t ti = 1; ti < s.tables.n; ++ti) out.insert(out.end(), s.tables[ti].ids, s.tables[ti].ids + s.tables[ti].rows);
    else
        out.assign(smallest->owner, smallest->owner + smallest->count);
    std::erase_if(out, [&](Id e) { return !(w.has<std::remove_const_t<Ts>>(e) && ...) || (w.has<Xs>(e) || ...); });
    return out;
}

template <class T> const T* reach(const Mut<T>& m, bool write) { return write ? &*m : &m.get(); }
template <class T> const T* reach(const T& v, bool) { return &v; }

// One query's visits and marks: each marks every value it may write, each_tracked what is written, here every third entity.
template <class... Ts, class... Xs> void check_query(World& w, Without<Xs...> without) {
    Store& s = w.store();
    auto q = w.query<Ts...>();
    (q.template without<Xs>(), ...);
    const std::vector<Id> expected = matching<Ts...>(w, without);
    REQUIRE(!expected.empty());
    std::vector<Id> seen;
    Marks marks;
    size_t misplaced = 0;
    auto expect_marks = [&](Id e, bool tags) {
        for (auto [type, writable] : {std::pair<TypeId, bool>(w.type<std::remove_const_t<Ts>>(), !std::is_const_v<Ts>)...})
            if (writable && (tags || s.type(type).size)) marks.push_back({e, type});
    };

    take_marks(w);
    q.each([&](Handle h, Ts&... v) {
        misplaced += s.id_at(s.slot_of(h)) != h.id || ((&v != w.get<std::remove_const_t<Ts>>(h)) || ...);
        expect_marks(h.id, false);
        seen.push_back(h.id);
    });
    std::sort(marks.begin(), marks.end());
    CHECK(seen == expected);
    CHECK(misplaced == 0);
    CHECK(take_marks(w) == marks);

    seen.clear();
    marks.clear();
    q.each_tracked([&](Handle h, TrackedArg<Ts>... v) {
        const bool write = seen.size() % 3 == 0;
        misplaced += s.id_at(s.slot_of(h)) != h.id || ((reach(v, write) != w.get<std::remove_const_t<Ts>>(h)) || ...);
        if (write) expect_marks(h.id, true);
        seen.push_back(h.id);
    });
    std::sort(marks.begin(), marks.end());
    CHECK(seen == expected);
    CHECK(misplaced == 0);
    CHECK(take_marks(w) == marks);
}
} // namespace

INDEX_CASE("query: every kind visits the entities that match, in order, and marks exactly those it should") {
    auto w = mixed_world(ix);
    SUBCASE("tables only") {
        check_query<t::Pos, const t::Vel>(*w, Without<>{});
        check_query<const t::Pos, const t::Vel>(*w, Without<>{});
        check_query<t::Pos, t::Frozen>(*w, Without<>{});
        check_query<const t::Pos, const t::Frozen>(*w, Without<>{});
        check_query<t::Pos, const t::Vel>(*w, Without<t::Frozen>{});
    }
    SUBCASE("tables and a sparse component, required or excluded") {
        check_query<t::Pos, t::Selected>(*w, Without<>{});
        check_query<const t::Pos, const t::Selected>(*w, Without<>{});
        check_query<t::Pos, const t::Selected>(*w, Without<t::Frozen>{});
        check_query<t::Pos, const t::Vel>(*w, Without<t::Selected>{});
        check_query<t::Pos, t::Selected>(*w, Without<t::Mass>{});
    }
    SUBCASE("sparse only") {
        check_query<t::Selected>(*w, Without<>{});
        check_query<const t::Selected, t::Mass>(*w, Without<>{});
        check_query<t::Mass>(*w, Without<t::Selected>{});
        check_query<const t::Selected>(*w, Without<t::Pos>{});
    }
}

INDEX_CASE("query: over tables only, structural changes wait for the outermost iteration and are applied also when it throws") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<Id> still, moving;
    for (int i = 0; i < 100; ++i) {
        still.push_back(w->create());
        w->set(still.back(), t::Pos{float(i), 0});
    }
    for (int i = 0; i < 100; ++i) {
        moving.push_back(w->create());
        w->set(moving.back(), t::Pos{float(i), 0});
        w->set(moving.back(), t::Vel{1, 2});
    }
    Id made;
    size_t visited = 0;
    w->query<t::Pos>().each([&](Id e, t::Pos&) {
        ++visited;
        if (e != still[0]) return;
        w->query<t::Vel>().each([&](Id mover, t::Vel&) {
            if (mover != moving[0]) return;
            made = w->create(e);
            w->set(made, t::Pos{7, 7});
            w->destroy(still[1]);
            w->set(still[2], t::Mass{1});
        });
        CHECK(!w->alive(made));
        CHECK(w->alive(still[1]));
        CHECK(!w->has<t::Mass>(still[2]));
    });
    CHECK(visited == 200);
    CHECK(w->parent(made) == still[0]);
    CHECK(w->has<t::Pos>(made));
    CHECK(!w->alive(still[1]));
    CHECK(w->has<t::Mass>(still[2]));

    struct Stop {};
    const TypeId pos = w->type<t::Pos>();
    Marks written{{moving[0], pos}, {moving[1], pos}, {moving[2], pos}};
    w->query<const t::Pos>().each([&](Id e, const t::Pos&) {
        if (!w->has<t::Vel>(e) && !w->has<t::Mass>(e) && e != still[0]) written.push_back({e, pos});
    });
    std::sort(written.begin(), written.end());
    take_marks(*w);
    CHECK_THROWS_AS(w->query<t::Pos>().each([&](Id e, t::Pos& p) {
        p.y = 1;
        if (e == moving[0]) w->destroy(still[0]);
        if (e == moving[2]) throw Stop{};
    }), Stop);
    CHECK(!w->iterating());
    CHECK(!w->alive(still[0]));
    CHECK(w->get<t::Pos>(moving[2])->y == 1);
    CHECK(take_marks(*w) == written);

    CHECK_THROWS_AS(w->query<t::Pos>().each_tracked([&](Id e, Mut<t::Pos> p) {
        if (e == moving[0] || e == moving[2]) p->y = 2;
        if (e == moving[1]) w->destroy(moving[3]);
        if (e == moving[2]) throw Stop{};
    }), Stop);
    CHECK(!w->iterating());
    CHECK(!w->alive(moving[3]));
    CHECK(take_marks(*w) == Marks{{moving[0], pos}, {moving[2], pos}});
}

INDEX_CASE("types: a read registers nothing, and finds the component once something else has made its type") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id e = w->create();
    const size_t known = w->store().type_count();
    CHECK(!w->get<t::Pos>(e));
    CHECK(!w->get<t::Selected>(e));
    CHECK(w->store().type_count() == known);
    TypeId pos = w->component(describe<t::Pos>());
    const t::Pos p{3, 4};
    w->store().add(e, pos, &p);
    w->write<t::Pos>(e)->y = 5;
    CHECK(w->get<t::Pos>(e)->x == 3);
    CHECK(w->get<t::Pos>(e)->y == 5);
    CHECK(w->type<t::Pos>() == pos);
}

INDEX_CASE("query: what a loop wrote before it threw is marked, over tables, over sparse components and over both") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<Id> all;
    for (int i = 0; i < 200; ++i) {
        all.push_back(w->create());
        w->set(all.back(), t::Pos{0, 0});
        w->set(all.back(), t::Selected{0});
    }
    struct Stop {};
    const TypeId pos = w->type<t::Pos>(), selected = w->type<t::Selected>();
    auto marks_of = [&](size_t n, std::initializer_list<TypeId> types) {
        Marks m;
        for (size_t i = 0; i < n; ++i)
            for (TypeId t : types) m.push_back({all[i], t});
        std::sort(m.begin(), m.end());
        return m;
    };
    take_marks(*w);
    int left = 100;
    auto stop_at_the_100th = [&] {
        if (--left == 0) throw Stop{};
    };
    CHECK_THROWS_AS(w->query<t::Pos>().each([&](Id, t::Pos& p) { p.x = 1, stop_at_the_100th(); }), Stop);
    CHECK(take_marks(*w) == marks_of(100, {pos}));
    left = 100;
    CHECK_THROWS_AS(w->query<t::Selected>().each([&](Id, t::Selected& s) { s.by = 1, stop_at_the_100th(); }), Stop);
    CHECK(take_marks(*w) == marks_of(100, {selected}));
    left = 100;
    CHECK_THROWS_AS((w->query<t::Pos, t::Selected>().each([&](Id, t::Pos& p, t::Selected&) { p.x = 2, stop_at_the_100th(); })), Stop);
    CHECK(take_marks(*w) == marks_of(100, {pos, selected}));
    CHECK_THROWS_AS(w->query<t::Pos>().each_chunk([&](size_t, const Id*, t::Pos* p) {
        p[0].x = 3;
        throw Stop{};
    }), Stop);
    CHECK(take_marks(*w) == marks_of(all.size(), {pos}));
}

INDEX_CASE("create: an id already in use is refused and changes nothing; a fresh id is past every one this device's ids reached") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    const TypeId pos = w->type<t::Pos>();
    const uint32_t table = s.table_for(&pos, 1);
    const Id parent = s.create(), made = s.create(parent), placed = s.create_in(table, parent), sent(0, 5000), foreign(7, 9000);
    REQUIRE(s.create_with_id(sent, parent));
    REQUIRE(s.create_in_with_id(foreign, table, parent));
    s.drain_log([](const StructOp&) {});
    for (Id taken : {made, placed, sent, foreign}) {
        const uint32_t slot = s.slot_of(taken);
        CHECK(!s.create_with_id(taken));
        CHECK(!s.create_in_with_id(taken, table));
        CHECK(!w->create_with_id(taken));
        CHECK(s.slot_of(taken) == slot);
        CHECK(s.parent(taken) == parent);
    }
    CHECK(s.log.n == 0);
    CHECK(s.kids(parent).size() == 4);

    CHECK(s.create(parent) == Id(0, 5001));
    CHECK(s.create_in(table, parent) == Id(0, 5002));
    CHECK(s.create_with_id(Id(0, 5003), parent));
    CHECK(s.create(parent) == Id(0, 5004));
    CHECK(!s.create_with_id(Id(0, 5002)));
    CHECK(s.kids(parent).size() == 8);
}

INDEX_CASE("step: systems in order, observers after, publish with authors") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<std::string> order;
    Id ball = w->create();
    w->set(ball, t::Pos{0, 10});
    w->set(ball, t::Vel{0, -1});
    w->system("gravity", [&](World& wd) {
        order.push_back("gravity");
        wd.query<t::Vel>().each([](Id, t::Vel& v) { v.y -= 1; });
    }, Author{0, 7});
    w->system("move", [&](World& wd) {
        order.push_back("move");
        wd.query<t::Pos, const t::Vel>().each([](Id, t::Pos& p, const t::Vel& v) { p.y += v.y; });
    }, Author{0, 8});
    w->system_before("move", "hits", [&](World& wd) {
        order.push_back("hits");
        wd.query<const t::Pos>().each([&](Id e, const t::Pos& p) {
            if (p.y < 5) wd.emit(e, t::Hit{p.y});
        });
    }, Author{0, 9});
    int hits = 0, set_seen = 0, added = 0;
    w->on<t::Hit>([&](World&, Id, const t::Hit&) { ++hits; });
    w->on_set<t::Pos>([&](World&, Id, const t::Pos&) { ++set_seen; });
    w->on_add<t::Mass>([&](World&, Id) { ++added; });
    std::vector<Change> last;
    w->on_publish([&](World&, std::span<const Change> ch, std::span<const LoggedOp>) { last.assign(ch.begin(), ch.end()); });
    w->step();
    CHECK(order == std::vector<std::string>{"gravity", "hits", "move"});
    bool vel_by_7 = false, pos_by_8 = false;
    for (auto& c : last) {
        vel_by_7 |= c.type == w->type<t::Vel>() && c.author.agent == 7;
        pos_by_8 |= c.type == w->type<t::Pos>() && c.author.agent == 8;
    }
    CHECK(vel_by_7);
    CHECK(pos_by_8);
    CHECK(set_seen >= 1);
    for (int i = 0; i < 5; ++i) w->step();
    CHECK(hits > 0);
    w->set(ball, t::Mass{1});
    w->step();
    CHECK(added == 1);
    CHECK(w->step_number() == 7);
}

INDEX_CASE("observers: components an element is created with count as added") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    TypeId key[2] = {std::min(w->type<t::Pos>(), w->type<t::Vel>()), std::max(w->type<t::Pos>(), w->type<t::Vel>())};
    uint32_t table = s.table_for(key, 2);
    int pos_added = 0, vel_added = 0;
    w->on_add<t::Pos>([&](World&, Id) { ++pos_added; });
    w->on_add<t::Vel>([&](World&, Id) { ++vel_added; });
    Id parent = w->create();
    for (int i = 0; i < 5; ++i) s.create_in(table, parent);
    w->step();
    CHECK(pos_added == 5);
    CHECK(vel_added == 5);
    CHECK(w->kids(parent).size() == 5);
}

INDEX_CASE("systems: replace and disable at runtime") {
    auto w = make_world(0, size_t(1) << 30, ix);
    int a = 0;
    w->system("tick", [&](World&) { a += 1; });
    w->step();
    w->replace_system("tick", [&](World&) { a += 10; });
    w->step();
    w->enable_system("tick", false);
    w->step();
    CHECK(a == 11);
}

INDEX_CASE("events: deleting a parent raises ParentGone for each child, also when the delete comes from sync") {
    auto w = make_world(0, size_t(1) << 30, ix);
    w->component<ParentGone>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    std::vector<std::pair<Id, Id>> heard;
    w->on<ParentGone>("listen", [&](World&, Id c, const ParentGone& e) { heard.push_back({c, e.parent}); });
    Id p = w->create(), a = w->create(p), b = w->create(p);
    w->step();
    w->destroy(p);
    w->step();
    CHECK(heard.size() == 2);
    for (auto [c, parent] : heard) {
        CHECK(parent == p);
        CHECK((c == a || c == b));
    }
    heard.clear();
    Id q = w->create(), c = w->create(q);
    w->step();
    w->store().destroy(q);
    w->collect(Author{1, 0});
    w->step();
    REQUIRE(heard.size() == 1);
    CHECK(heard[0].first == c);
    w->remove_observer("listen");
    CHECK(!w->has_observer("listen"));
}

INDEX_CASE("events: what a handler wrote waits for the step's end under the handler's author") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id mine = w->create(), handled = w->create();
    for (Id e : {mine, handled}) w->set(e, t::Pos{});
    w->on<ParentGone>([&](World& world, Id e, const ParentGone&) { world.write<t::Pos>(e)->x = 1; }, Author{0, 9});
    w->step();
    w->write<t::Pos>(mine)->x = 1;
    w->emit(handled, ParentGone{});
    w->dispatch();
    std::map<uint64_t, uint16_t> by;
    for (const Change& c : w->step_changes()) by[c.id.v] = c.author.agent;
    CHECK(by == std::map<uint64_t, uint16_t>{{mine.v, 0}, {handled.v, 9}});
}

INDEX_CASE("query: chunks hand whole columns to bulk code and mark what they may write") {
    auto w = make_world(0, size_t(1) << 30, ix);
    for (int i = 0; i < 300; ++i) {
        Id e = w->create();
        w->set(e, t::Pos{float(i), 0});
        w->set(e, t::Vel{1, 2});
        if (i % 3 == 0) w->add<t::Frozen>(e);
    }
    w->step();
    size_t rows = 0, chunks = 0;
    w->query<t::Pos, const t::Vel>().each_chunk([&](size_t n, const Id*, t::Pos* p, const t::Vel* v) {
        for (size_t i = 0; i < n; ++i) p[i].x += v[i].x;
        rows += n;
        ++chunks;
    });
    CHECK(rows == 300);
    CHECK(chunks == 2);
    size_t pos_changes = 0, vel_changes = 0;
    for (const Change& c : w->step_changes()) {
        pos_changes += c.type == w->type<t::Pos>();
        vel_changes += c.type == w->type<t::Vel>();
    }
    CHECK(pos_changes == 300);
    CHECK(vel_changes == 0);
}

INDEX_CASE("systems: a named system can be run now, as its author") {
    auto w = make_world(0, size_t(1) << 30, ix);
    int runs = 0;
    Id e = w->create();
    w->system("bump", [&](World& wd) {
        ++runs;
        wd.set(e, t::Pos{1, 1});
    }, Author{0, 9});
    w->run_system("bump");
    CHECK(runs == 1);
    bool by_agent = false;
    for (const Change& c : w->step_changes()) by_agent |= c.id == e && c.author.agent == 9;
    CHECK(by_agent);
}

namespace {
struct Ping {
    uint32_t n;
};
struct Pong {
    uint64_t a, b, c, d;
};
} // namespace

DV_FIELDS(Ping, n)
DV_FIELDS(Pong, a, b, c, d)

TEST_CASE("types: each unbound C++ type has a placeholder of its own; observers registered meanwhile fire once it binds") {
    auto w = World::create(0, size_t(1) << 30);
    w->follow_registry(true);
    w->store().wire_mapped = true;
    std::vector<std::string> errors;
    w->on_error = [&](const std::string& m) { errors.push_back(m); };
    TypeId ping = w->type<Ping>(), pong = w->type<Pong>();
    CHECK(unbound(ping));
    CHECK(unbound(pong));
    CHECK(ping != pong);
    int pings = 0, pongs = 0;
    w->on<Ping>([&](World&, Id, const Ping& p) { pings += int(p.n); });
    w->on<Pong>([&](World&, Id, const Pong& p) { pongs += int(p.d); });
    Id e = w->create();
    w->emit(e, Ping{3});
    w->step();
    CHECK(pings == 3);
    CHECK(pongs == 0);

    TypeId real = w->store().register_type(describe<Ping>());
    w->store().map_wire(real, 40);
    w->rebind_types();
    CHECK(w->type<Ping>() == real);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].find("Pong") != std::string::npos);
    w->emit(e, Ping{4});
    w->step();
    CHECK(pings == 7);
    CHECK(pongs == 0);
}

INDEX_CASE("query: a query that writes visits every element, whichever device made it; bulk runs cover them all") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    std::vector<Id> ids;
    t::Pos zero{0, 0};
    for (uint64_t i = 1; i <= 12; ++i) {
        Id id(uint16_t(i % 3 == 0 ? 5 : 0), 1000 + i);
        s.create_with_id(id);
        s.add(id, w->type<t::Pos>(), &zero);
        ids.push_back(id);
    }
    s.drain_changes([](Id, TypeId, const void*) {});
    w->query<t::Pos>().each([](Id, t::Pos& p) { p.x += 1; });
    w->query<t::Pos>().each_chunk([&](size_t n, const Id*, t::Pos* p) {
        for (size_t i = 0; i < n; ++i) p[i].y += 1;
    });
    std::set<uint64_t> changed;
    s.drain_changes([&](Id id, TypeId, const void*) { changed.insert(id.v); });
    for (Id id : ids) {
        CHECK(w->get<t::Pos>(id)->x == 1);
        CHECK(w->get<t::Pos>(id)->y == 1);
        CHECK(changed.count(id.v) == 1);
    }
}

TEST_CASE("observer rounds: a round hook runs once a round, after its observers and before its changes are collected") {
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    w->set(e, t::Pos{0, 0});
    w->step();
    std::vector<std::string> order;
    w->on<t::Hit>([&](World&, Id, const t::Hit& h) { order.push_back("hit " + std::to_string(int(h.force))); });
    w->on_set<t::Pos>([&](World&, Id, const t::Pos& p) { order.push_back("pos " + std::to_string(int(p.x))); });
    int rounds = 0;
    uint64_t hook = w->on_observer_round([&](World& world) {
        order.push_back("round");
        // What the hook changes and emits is heard in the next round.
        if (++rounds == 1) {
            world.write<t::Pos>(e)->x = 5;
            world.emit(e, t::Hit{2});
        }
    });
    w->emit(e, t::Hit{1});
    w->step();
    CHECK(order == std::vector<std::string>{"hit 1", "round", "pos 5", "hit 2", "round"});

    w->remove_hook(hook);
    order.clear();
    w->emit(e, t::Hit{3});
    w->step();
    CHECK(order == std::vector<std::string>{"hit 3"});
    CHECK(rounds == 2);
}

TEST_CASE("observer rounds: a round hook alone still gets its rounds") {
    auto w = test_world(0, size_t(1) << 30);
    int rounds = 0;
    w->on_observer_round([&](World&) { ++rounds; });
    w->step();
    CHECK(rounds == 1);
}

TEST_CASE("observer rounds: set_event_step is what event_step() reads while code outside dispatch delivers an event") {
    auto w = test_world(0, size_t(1) << 30);
    w->step();
    w->step();
    CHECK(w->event_step() == w->board_step());
    w->set_event_step(1);
    CHECK(w->event_step() == 1);
    w->set_event_step(World::kNoEventStep);
    CHECK(w->event_step() == w->board_step());
}

TEST_CASE("observer rounds: an observer registered by type number hears its type's events and goes by name") {
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    std::vector<float> heard;
    w->on_raw(w->type<t::Hit>(), "raw hits", [&](World&, Id id, const void* d) {
        if (id == e) heard.push_back(static_cast<const t::Hit*>(d)->force);
    });
    CHECK(w->has_observer("raw hits"));
    w->emit(e, t::Hit{4});
    w->step();
    CHECK(heard == std::vector<float>{4});
    w->remove_observer("raw hits");
    CHECK_FALSE(w->has_observer("raw hits"));
    w->emit(e, t::Hit{5});
    w->step();
    CHECK(heard == std::vector<float>{4});
}

INDEX_CASE("create: with its components an element is as if made and then given each, but written once and in its table") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    Id parent = w->create();
    std::vector<Id> added;
    w->on_add<t::Vel>([&](World&, Id id) { added.push_back(id); });
    w->step();
    Id a = w->create(parent, t::Pos{1, 2}, t::Vel{3, 4}, t::Selected{5}, t::Frozen{});
    Id b = w->create(parent);
    w->set(b, t::Vel{3, 4});
    w->set(b, t::Frozen{});
    w->set(b, t::Selected{5});
    w->set(b, t::Pos{1, 2});
    CHECK(s.loc(a)->table == s.loc(b)->table);
    for (Id e : {a, b}) {
        CHECK(w->parent(e) == parent);
        CHECK(w->get<t::Pos>(e)->y == 2);
        CHECK(w->get<t::Vel>(e)->x == 3);
        CHECK(w->get<t::Selected>(e)->by == 5);
        CHECK(w->has<t::Frozen>(e));
    }
    std::map<uint64_t, std::set<TypeId>> changed;
    for (const Change& c : w->step_changes()) changed[c.id.v].insert(c.type);
    CHECK(changed[a.v] == changed[b.v]);
    CHECK(changed[a.v].size() == 3);
    w->step();
    CHECK(added == std::vector<Id>{a, b});

    // A value read from another element may move as the new row is made.
    for (int i = 0; i < 300; ++i) {
        Id c = w->create(a, *w->get<t::Pos>(a), *w->get<t::Selected>(a));
        REQUIRE(w->get<t::Pos>(c)->y == 2);
        REQUIRE(w->get<t::Selected>(c)->by == 5);
    }
    // Inside a query it is made when the query ends, as create() is.
    Id late;
    w->query<const t::Vel>().each([&](Id, const t::Vel&) {
        if (!late) late = w->create(parent, t::Pos{7, 7}, t::Selected{8});
        CHECK(!w->alive(late));
    });
    CHECK(w->get<t::Pos>(late)->x == 7);
    CHECK(w->get<t::Selected>(late)->by == 8);
}

INDEX_CASE("events: an observer that removes itself or another while it runs ends safely, and one added hears the next event") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id e = w->create();
    std::string heard;
    std::string kept(100, 'k');
    w->on<t::Hit>("self", [&heard, kept](World& w, Id, const t::Hit&) {
        w.remove_observer("self");
        w.remove_observer("other");
        w.on<t::Hit>("new", [&heard](World&, Id, const t::Hit&) { heard += "n"; });
        heard += kept.size() == 100 ? "s" : "?";
    });
    w->on<t::Hit>("other", [&heard](World&, Id, const t::Hit&) { heard += "o"; });
    w->emit(e, t::Hit{});
    w->emit(e, t::Hit{});
    w->dispatch();
    CHECK(heard == "sn");
    CHECK(!w->has_observer("self"));
    CHECK(!w->has_observer("other"));
    CHECK(w->has_observer("new"));
}

INDEX_CASE("events: observers take turns at each event, and each event keeps its step") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id e = w->create();
    std::string heard;
    auto emit_two = [&] {
        for (int i = 1; i <= 2; ++i) {
            t::Hit h{float(i)};
            w->emit_raw(w->type<t::Hit>(), e, &h, sizeof(h), uint64_t(i * 10));
        }
        w->dispatch();
        return std::exchange(heard, {});
    };
    w->on<t::Hit>("a", [&heard](World& w, Id, const t::Hit& h) { heard += "a" + std::to_string(int(h.force)) + "@" + std::to_string(w.event_step()) + " "; });
    CHECK(emit_two() == "a1@10 a2@20 ");
    w->on<t::Hit>("b", [&heard](World&, Id, const t::Hit& h) { heard += "b" + std::to_string(int(h.force)) + " "; });
    CHECK(emit_two() == "a1@10 b1 a2@20 b2 ");
}

INDEX_CASE("events: an observer that joins hears the rest of the row, and one that dispatches loses none of it") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Id e = w->create();
    std::string heard;
    w->on<t::Hit>("first", [&heard](World& w, Id, const t::Hit& h) {
        heard += std::to_string(int(h.force));
        if (h.force == 1) w.dispatch();
        if (h.force == 2) w.on<t::Hit>("late", [&heard](World&, Id, const t::Hit&) { heard += "l"; });
    });
    for (int i = 1; i <= 4; ++i) w->emit(e, t::Hit{float(i)});
    w->dispatch();
    CHECK(heard == "123l4l");
}
