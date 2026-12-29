#include <doctest/doctest.h>

#include "index_cases.hpp"

#include <chrono>
#include <csignal>
#include <map>
#include <random>
#include <set>
#include <thread>

#if defined(__linux__)
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "davinci/framework.hpp"
#include "test_components.hpp"

using namespace dv;

// Two components without DV_FIELDS, whose layout the compiler reports.
namespace plain {
struct Speed {
    double v;
    uint32_t gear;
};
struct Still {};
} // namespace plain

// Seven bytes after `kind` belong to no field; of Bare the compiler reports no field at all.
namespace padded {
struct Gapped {
    uint8_t kind;
    double at;
};
struct Bare {
    uint8_t kind;
    double at;
};
} // namespace padded
DV_FIELDS(padded::Gapped, kind, at)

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

template <class W> concept LooksUpHandles = requires(const W& w, Id id) { w.handle(id); };

TEST_CASE("handles: a handle is an entity's id and nothing more, so none is looked up") {
    CHECK(sizeof(Handle) == sizeof(Id));
    CHECK(!LooksUpHandles<World>);
}

INDEX_CASE("query: results name their entity, which is found as long as it lives and never again") {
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
    const uint32_t run = slot_run(w->store(), seen[0]);
    for (Id e : ids)
        if (slot_run(w->store(), e) == run) w->destroy(e);
    CHECK(!w->alive(seen[0]));
    Apart apart;
    const Id fresh = apart(*w);
    CHECK(slot_run(w->store(), fresh) == run);
    w->set(fresh, t::Pos{-1, 0});
    CHECK(!w->alive(seen[0]));
    CHECK(!w->get<t::Pos>(seen[0]));
    CHECK(w->alive(seen.back()));
}

INDEX_CASE("handles: still find their entities after structural changes deferred during a query") {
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

// Entities over several tables, one with several blocks of rows, some deleted so rows and pool entries moved.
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

// Adds the marks a query leaves on an entity it wrote to.
template <class... Ts> void add_marks(World& w, Id e, bool tags, Marks& marks) {
    for (auto [type, writable] : {std::pair<TypeId, bool>(w.type<std::remove_const_t<Ts>>(), !std::is_const_v<Ts>)...})
        if (writable && (tags || w.store().type(type).size)) marks.push_back({e, type});
}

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

    take_marks(w);
    q.each([&](Handle h, Ts&... v) {
        misplaced += s.id_at(s.slot_of(h)) != h.id || ((&v != w.get<std::remove_const_t<Ts>>(h)) || ...);
        add_marks<Ts...>(w, h, false, marks);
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
        if (write) add_marks<Ts...>(w, h, true, marks);
        seen.push_back(h.id);
    });
    std::sort(marks.begin(), marks.end());
    CHECK(seen == expected);
    CHECK(misplaced == 0);
    CHECK(take_marks(w) == marks);
}

struct Stop {};

// Both loops of a query stopped by a throw half way: marked is what they wrote until then, with the entity it threw at.
template <class... Ts, class... Xs> void check_stopped(World& w, Without<Xs...> without) {
    auto q = w.query<Ts...>();
    (q.template without<Xs>(), ...);
    const size_t half = matching<Ts...>(w, without).size() / 2;
    REQUIRE(half > 1);
    size_t seen = 0;
    Marks marks;

    take_marks(w);
    CHECK_THROWS_AS(q.each([&](Handle h, Ts&...) {
        add_marks<Ts...>(w, h, false, marks);
        if (++seen == half) throw Stop{};
    }), Stop);
    std::sort(marks.begin(), marks.end());
    CHECK(seen == half);
    CHECK(take_marks(w) == marks);

    seen = 0;
    marks.clear();
    CHECK_THROWS_AS(q.each_tracked([&](Handle h, TrackedArg<Ts>... v) {
        const bool write = seen % 3 == 0;
        (void(reach(v, write)), ...);
        if (write) add_marks<Ts...>(w, h, true, marks);
        if (++seen == half) throw Stop{};
    }), Stop);
    std::sort(marks.begin(), marks.end());
    CHECK(seen == half);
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

INDEX_CASE("query: a loop of any kind that throws leaves marked what it wrote until then") {
    auto w = mixed_world(ix);
    SUBCASE("tables only") {
        check_stopped<t::Pos, const t::Vel>(*w, Without<>{});
        check_stopped<t::Pos, t::Frozen>(*w, Without<>{});
        check_stopped<t::Pos, t::Vel>(*w, Without<t::Frozen>{});
    }
    SUBCASE("tables and a sparse component, required or excluded") {
        check_stopped<t::Pos, t::Selected>(*w, Without<>{});
        check_stopped<t::Pos, const t::Vel>(*w, Without<t::Selected>{});
    }
    SUBCASE("sparse only") {
        check_stopped<t::Selected>(*w, Without<>{});
        check_stopped<const t::Selected, t::Mass>(*w, Without<t::Frozen>{});
    }
    SUBCASE("a table's chunk") {
        const TypeId pos = w->type<t::Pos>();
        size_t chunks = 0;
        Marks marks;
        take_marks(*w);
        auto q = w->query<t::Pos, const t::Vel>();
        CHECK_THROWS_AS(q.each_chunk([&](size_t n, const Id* ids, t::Pos* p, const t::Vel*) {
            for (size_t i = 0; i < n; ++i) marks.push_back({ids[i], pos});
            p[0].y = 5;
            if (++chunks == 2) throw Stop{};
        }), Stop);
        std::sort(marks.begin(), marks.end());
        CHECK(take_marks(*w) == marks);
    }
}

INDEX_CASE("query: a component without DV_FIELDS is visited, written and marked like any other") {
    static const std::map<std::string, TypeDesc, std::less<>> layouts = [] {
        std::map<std::string, TypeDesc, std::less<>> m;
        TypeDesc speed;
        speed.name = "Speed";
        speed.size = sizeof(plain::Speed);
        speed.align = alignof(plain::Speed);
        speed.fields = {{"v", 0, 8, 1, Scalar::F64}, {"gear", 8, 4, 1, Scalar::U32}};
        TypeDesc still;
        still.name = "Still";
        still.flags = kTypeTag;
        m.emplace(detail::cxx_name<plain::Speed>(), speed);
        m.emplace(detail::cxx_name<plain::Still>(), still);
        return m;
    }();
    struct Compiled {
        Compiled() {
            set_compiled_layouts([](std::string_view cxx_name) -> const TypeDesc* {
                auto it = layouts.find(cxx_name);
                return it == layouts.end() ? nullptr : &it->second;
            });
        }
        ~Compiled() { set_compiled_layouts(nullptr); }
    } compiled;

    auto w = make_world(0, size_t(1) << 30, ix);
    for (uint32_t i = 0; i < 3 * kBlockRows; ++i) {
        const Id e = w->create();
        if (i % 5) w->set(e, plain::Speed{double(i), i % 6});
        if (i % 2) w->add<plain::Still>(e);
        if (i % 3 == 0) w->set(e, t::Selected{i});
    }
    check_query<plain::Speed, const plain::Still>(*w, Without<>{});
    check_query<plain::Speed>(*w, Without<plain::Still>{});
    check_query<const plain::Speed, t::Selected>(*w, Without<>{});
    w->query<plain::Speed, const plain::Still>().each([](Id, plain::Speed& s, const plain::Still&) { s.v = -double(s.gear); });
    size_t wrong = 0;
    w->query<const plain::Speed>().each([&](Id e, const plain::Speed& s) { wrong += (s.v == -double(s.gear)) != w->has<plain::Still>(e); });
    CHECK(wrong == 0);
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

    const TypeId pos = w->type<t::Pos>();
    Marks written;
    take_marks(*w);
    CHECK_THROWS_AS(w->query<t::Pos>().each([&](Id e, t::Pos& p) {
        p.y = 1;
        if (e != still[0]) written.push_back({e, pos});
        if (e == moving[0]) w->destroy(still[0]);
        if (e == moving[2]) throw Stop{};
    }), Stop);
    CHECK(!w->iterating());
    CHECK(!w->alive(still[0]));
    CHECK(w->get<t::Pos>(moving[2])->y == 1);
    std::sort(written.begin(), written.end());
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

INDEX_CASE("changes: a step's values come out type by type, and what was made, added, moved and removed in its exact order") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const TypeId pos = w->type<t::Pos>(), vel = w->type<t::Vel>(), mass = w->type<t::Mass>(), sel = w->type<t::Selected>();
    const Id a = w->create(), b = w->create(), c = w->create();
    for (Id e : {a, b, c}) w->set(e, t::Pos{1, 2});
    for (Id e : {b, c}) w->set(e, t::Vel{1, 2});
    for (Id e : {a, c}) w->set(e, t::Selected{1});
    w->set(c, t::Mass{1});
    std::vector<TypeId> order;
    for (const Change& change : w->step_changes())
        if (order.empty() || order.back() != change.type) order.push_back(change.type);
    CHECK(order == std::vector<TypeId>{pos, vel, mass, sel});

    w->step();
    const Id made = w->create();
    w->set(made, t::Vel{3, 4});
    w->set(a, t::Mass{2});
    w->set_parent(made, a);
    w->remove<t::Pos>(b);
    w->destroy(c);
    using Entry = std::tuple<Op, Id, TypeId>;
    std::vector<Entry> log;
    for (const LoggedOp& l : w->step_ops()) log.push_back({l.op.op, l.op.id, l.op.op == Op::Add || l.op.op == Op::Remove ? l.op.type : kNoType});
    CHECK(log == std::vector<Entry>{{Op::Create, made, kNoType}, {Op::Add, made, vel}, {Op::Add, a, mass}, {Op::Parent, made, kNoType},
                                    {Op::Remove, b, pos}, {Op::Remove, c, sel}, {Op::Destroy, c, kNoType}});
}

INDEX_CASE("changes: a pool that empties in the step it was written in and fills again has each new value collected") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const size_t many = size_t(64) * kBlockRows;
    std::vector<Id> ids;
    for (size_t i = 0; i <= many; ++i) ids.push_back(w->create());
    for (Id e : ids) w->set(e, t::Selected{1});
    for (Id e : ids) w->remove<t::Selected>(e);
    CHECK(take_marks(*w).empty());
    for (size_t i = 0; i < many; ++i) w->set(ids[i], t::Selected{1});
    CHECK(take_marks(*w).size() == many);
    w->set(ids[many], t::Selected{1});
    CHECK(take_marks(*w) == Marks{{ids[many], w->type<t::Selected>()}});
}

INDEX_CASE("model check: a value written in a step, in whatever way, is collected once, and nothing else is") {
    auto w = make_world(0, size_t(1) << 30, ix);
    Store& s = w->store();
    const TypeId pos = w->type<t::Pos>(), vel = w->type<t::Vel>(), big = w->type<t::Big>(), frozen = w->type<t::Frozen>(),
                 sel = w->type<t::Selected>(), hit = w->component<t::Hit>(Storage::Sparse);
    uint32_t layouts = 0;
    // A type of so many numbers, known by its description alone, so its layout can change.
    auto described = [&](Storage storage) {
        ++layouts;
        TypeDesc d;
        d.name = storage == Storage::Sparse ? "model::Pooled" : "model::Rowed";
        d.storage = storage;
        d.size = 4 * layouts;
        d.align = 4;
        for (uint32_t i = 0; i < layouts; ++i) d.fields.push_back({"v" + std::to_string(i), 4 * i, 4, 1, Scalar::F32});
        return w->component(d);
    };
    std::vector<TypeId> types{pos, vel, big, frozen, sel, hit, described(Storage::Table), described(Storage::Sparse)};
    std::mt19937_64 rng(2);
    std::vector<Id> ids;
    std::map<Id, std::set<TypeId>> has;
    std::set<std::pair<Id, TypeId>> written;
    auto wrote = [&](Id e, TypeId t) {
        if (s.type(t).size) written.insert({e, t});
    };
    enum class How { InTable, SetEach, WithValues };
    auto make = [&](std::vector<TypeId> in, How how) {
        std::sort(in.begin(), in.end());
        in.erase(std::unique(in.begin(), in.end()), in.end());
        static const t::Big value{};
        std::vector<ComponentValue> values;
        if (how == How::WithValues)
            for (TypeId t : in) values.push_back({t, &value});
        const Id e = how == How::InTable ? s.create_in(s.table_for(in.data(), uint32_t(in.size()))) : w->create_raw({}, values);
        ids.push_back(e);
        for (TypeId t : in) {
            if (how == How::SetEach) w->set_raw(e, t, nullptr);
            has[e].insert(t);
            wrote(e, t);
        }
    };
    auto destroy = [&](size_t i) {
        for (TypeId t : types) written.erase({ids[i], t});
        has.erase(ids[i]);
        w->destroy(ids[i]);
        ids[i] = ids.back();
        ids.pop_back();
    };
    auto write_one = [&](Id e, TypeId t) {
        static const t::Big value{};
        switch (rng() % 4) {
        case 0: w->set_raw(e, t, &value); break;
        case 1: w->touch(e, t); break;
        case 2: s.mark(e, t); break;
        default:
            if (t == pos) w->write<t::Pos>(e)->x += 1;
            else if (t == vel) *w->write<t::Vel>(e) = {1, 2};
            else if (t == big) w->write<t::Big>(e)->m[63] = 1;
            else if (t == sel) w->write<t::Selected>(e)->by += 1;
            else if (t == hit) w->write<t::Hit>(e)->force = 1;
            else w->set_raw(e, t, &value);
        }
        wrote(e, t);
    };
    auto copy_one = [&](Id e) {
        const Id twin = w->copy(e);
        ids.push_back(twin);
        has[twin] = has[e];
        for (TypeId t : has[twin]) wrote(twin, t);
    };
    // Every value of the type moves to a new one.
    auto change_layout = [&](TypeId& t) {
        const TypeId next = described(s.type(t).storage);
        for (auto& [e, held] : has)
            if (held.erase(t)) {
                held.insert(next);
                written.erase({e, t});
                wrote(e, next);
            }
        t = next;
    };
    // One loop over a query, of a kind chosen at random.
    auto write_many = [&] {
        auto expect = [&](std::set<TypeId> named, std::set<TypeId> writable) {
            for (const auto& [e, held] : has)
                if (std::includes(held.begin(), held.end(), named.begin(), named.end()))
                    for (TypeId t : writable) wrote(e, t);
        };
        size_t n = 0;
        switch (rng() % 7) {
        case 0:
            w->query<t::Pos, const t::Vel>().each([](Id, t::Pos& p, const t::Vel& v) { p.x += v.x; });
            return expect({pos, vel}, {pos});
        case 1:
            w->query<t::Vel>().each_chunk([](size_t, const Id*, t::Vel* v) { v->x = 1; });
            return expect({vel}, {vel});
        case 2:
            w->query<t::Selected, t::Hit>().each([](Id, t::Selected& by, t::Hit& h) { h.force = float(++by.by); });
            return expect({sel, hit}, {sel, hit});
        case 3:
            w->query<t::Big, const t::Selected>().each([](Id, t::Big& b, const t::Selected& by) { b.m[0] = float(by.by); });
            return expect({big, sel}, {big});
        case 4:
            w->query<t::Pos, t::Selected>().each_tracked([&](Id e, Mut<t::Pos> p, Mut<t::Selected> by) {
                if (n++ % 3 == 0) {
                    p->x = 2;
                    wrote(e, pos);
                }
                if (n % 5 == 0) {
                    by->by = 2;
                    wrote(e, sel);
                }
            });
            return;
        case 5:
            w->query<const t::Vel>().each([&](Id, const t::Vel&) {
                if (n++ % 50) return;
                static const t::Big value{};
                const Id e = ids[rng() % ids.size()];
                const TypeId t = types[rng() % types.size()];
                w->set_raw(e, t, &value);
                has[e].insert(t);
                wrote(e, t);
            });
            return;
        default:
            const size_t last = 1 + rng() % 3000;
            try {
                w->query<t::Big>().each([&](Id e, t::Big& b) {
                    b.m[1] = 3;
                    wrote(e, big);
                    if (++n == last) throw Stop{};
                });
            } catch (const Stop&) {
            }
        }
    };
    for (int round = 0; round < 48; ++round) {
        CAPTURE(round);
        if (ids.size() < 5000 && round % 4 == 0)
            for (int i = 0; i < 4000; ++i) make({pos, vel, big}, How::InTable);
        for (int i = 0; i < 60; ++i) make({types[rng() % types.size()], types[rng() % types.size()]}, i % 2 ? How::SetEach : How::WithValues);
        for (int i = 0; i < 400; ++i) {
            const size_t at = rng() % ids.size();
            const Id e = ids[at];
            const TypeId t = types[rng() % types.size()];
            const uint64_t what = rng() % 8;
            if (what == 0) {
                if (rng() % 4) destroy(at);
                else copy_one(e);
            } else if (what < 3 && has[e].count(t)) {
                w->remove_raw(e, t);
                has[e].erase(t);
                written.erase({e, t});
            } else if (has[e].count(t)) {
                write_one(e, t);
            } else {
                w->set_raw(e, t, nullptr);
                has[e].insert(t);
                wrote(e, t);
            }
        }
        for (uint64_t i = rng() % 3; i > 0; --i) write_many();
        if (round % 6 == 5) change_layout(types[6 + rng() % 2]);
        const bool shrink = round % 16 == 15;
        while (shrink && ids.size() > 50) destroy(rng() % ids.size());

        std::vector<std::pair<Id, TypeId>> collected;
        for (const Change& c : w->step_changes()) collected.push_back({c.id, c.type});
        std::sort(collected.begin(), collected.end());
        REQUIRE(collected == std::vector<std::pair<Id, TypeId>>(written.begin(), written.end()));
        written.clear();
        // After a shrink the memory left over goes back.
        for (uint64_t i = 0; i < (shrink ? Store::kIdleSteps + 10 : 1); ++i) w->step();
        REQUIRE(w->step_changes().empty());
    }
}

namespace {
// The board process's world and agents' code's over one store, as in shared memory.
struct TwoProcesses {
    std::unique_ptr<World> home;
    World code{&home->store()};
    std::vector<Id> ids;
    TypeId pos = home->type<t::Pos>(), by = home->type<t::Selected>();

    explicit TwoProcesses(Slots ix, uint32_t n = 3 * kBlockRows) : home(make_world(0, size_t(1) << 30, ix)) {
        for (uint32_t i = 0; i < n; ++i) make();
        take_marks(*home);
        code.set_deferred(true);
    }
    void make() {
        const Id e = home->create();
        home->set(e, t::Pos{float(ids.size()), 0});
        home->set(e, t::Selected{uint32_t(ids.size())});
        ids.push_back(e);
    }
    // What the board process finds changed after a turn of agents' code.
    template <class F> Marks turn(F&& run) {
        try {
            run(code);
        } catch (const Stop&) {
        }
        code.end_turn();
        return take_marks(*home);
    }
    Marks every(TypeId t) const {
        Marks out;
        for (Id e : ids) out.push_back({e, t});
        std::sort(out.begin(), out.end());
        return out;
    }
};
} // namespace

INDEX_CASE("agents' code: a loop over a table changes the rows it left different, whatever it visited") {
    TwoProcesses p(ix);
    const Id one = p.ids[1500];
    CHECK(p.turn([](World& w) { w.query<t::Pos>().each([](Id, t::Pos&) {}); }).empty());
    CHECK(p.turn([](World& w) { w.query<t::Pos>().each([](Id, t::Pos& v) { v.y += 1, v.y -= 1; }); }).empty());
    CHECK(p.turn([&](World& w) { w.query<t::Pos>().each([&](Id e, t::Pos& v) { v.y += e == one; }); }) == Marks{{one, p.pos}});
    CHECK(p.home->get<t::Pos>(one)->y == 1);
    CHECK(p.turn([](World& w) { w.query<t::Pos>().each([](Id, t::Pos& v) { v.y += 1; }); }) == p.every(p.pos));
    CHECK(p.turn([](World& w) { w.query<t::Pos>().each([](Id, t::Pos&) {}); }).empty());
}

INDEX_CASE("agents' code: so does a loop over whole columns, over a sparse component, and one that marks only what it writes through") {
    TwoProcesses p(ix);
    const Id one = p.ids[kBlockRows - 1], two = p.ids[kBlockRows];
    CHECK(p.turn([](World& w) { w.query<t::Pos>().each_chunk([](size_t, const Id*, t::Pos*) {}); }).empty());
    CHECK(p.turn([](World& w) { w.query<t::Pos>().each_chunk([](size_t, const Id*, t::Pos* v) { v[kBlockRows - 1].y = v[kBlockRows].y = 9; }); }) ==
          Marks{{one, p.pos}, {two, p.pos}});

    CHECK(p.turn([](World& w) { w.query<t::Selected>().each([](Id, t::Selected&) {}); }).empty());
    CHECK(p.turn([&](World& w) { w.query<t::Selected>().each([&](Id e, t::Selected& s) { s.by += e == two; }); }) == Marks{{two, p.by}});
    CHECK(p.turn([&](World& w) {
        w.query<t::Pos, t::Selected>().each([&](Id e, t::Pos& v, t::Selected& s) { v.y += e == one, s.by += e == two; });
    }) == Marks{{one, p.pos}, {two, p.by}});

    CHECK(p.turn([](World& w) { w.query<t::Pos>().each_tracked([](Id, Mut<t::Pos> v) { v->y = v.get().y; }); }).empty());
    CHECK(p.turn([&](World& w) {
        w.query<t::Pos>().each_tracked([&](Id e, Mut<t::Pos> v) {
            if (e == one) v->y = 100;
        });
    }) == Marks{{one, p.pos}});
    CHECK(p.turn([&](World& w) {
        w.query<const t::Pos, t::Selected>().each_tracked([&](Id e, const t::Pos&, Mut<t::Selected> s) { s->by += e == two; });
    }) == Marks{{two, p.by}});
}

INDEX_CASE("agents' code: a value set, added again or written by id counts only when it is different") {
    TwoProcesses p(ix, 10);
    const Id e = p.ids[4];
    CHECK(p.turn([&](World& w) { w.set(e, *w.get<t::Pos>(e)); }).empty());
    CHECK(p.turn([&](World& w) { w.add<t::Pos>(e); }).empty());
    CHECK(p.turn([&](World& w) { w.set(e, t::Pos{1, 2}); }) == Marks{{e, p.pos}});
    CHECK(p.home->get<t::Pos>(e)->y == 2);
    CHECK(p.turn([&](World& w) { w.set(e, t::Selected{70}); }) == Marks{{e, p.by}});
    CHECK(p.turn([&](World& w) { w.set(e, t::Selected{70}); }).empty());
    CHECK(p.turn([&](World& w) { *w.write<t::Pos>(e) = {1, 2}; }).empty());
    CHECK(p.turn([&](World& w) { w.write<t::Pos>(e)->y = 3; }) == Marks{{e, p.pos}});
    CHECK(p.turn([&](World& w) { w.write<t::Selected>(e)->by = 71; }) == Marks{{e, p.by}});
}

INDEX_CASE("agents' code: a loop in a loop, one that throws, and a pointer kept from a loop that has ended") {
    TwoProcesses p(ix);
    const Id one = p.ids[7], two = p.ids[1030], last = p.ids.back();
    CHECK(p.turn([&](World& w) {
        w.query<t::Pos>().each([&](Id e, t::Pos& v) {
            if (e == one) w.query<t::Pos>().each([&](Id inner, t::Pos& u) { u.y += inner == two; });
            v.y += e == last;
        });
    }) == Marks{{two, p.pos}, {last, p.pos}});
    CHECK(p.turn([&](World& w) {
        w.query<t::Pos>().each([&](Id e, t::Pos& v) {
            v.y += e == one || e == two;
            if (e == two) throw Stop{};
        });
    }) == Marks{{one, p.pos}, {two, p.pos}});
    CHECK(p.turn([&](World& w) {
        t::Pos* kept = nullptr;
        w.query<t::Pos>().each([&](Id, t::Pos& v) { kept = &v; });
        w.set(one, t::Pos{-1, -1});
        kept->y = 77;
    }) == Marks{{one, p.pos}, {last, p.pos}});
}

INDEX_CASE("agents' code: what the board process wrote before the turn stays changed, whatever the turn does") {
    TwoProcesses p(ix);
    const Id ours = p.ids[10], both = p.ids[20], theirs = p.ids[30];
    p.home->write<t::Pos>(ours)->y = 5;
    p.home->write<t::Pos>(both)->y = 5;
    CHECK(p.turn([&](World& w) { w.query<t::Pos>().each([&](Id e, t::Pos& v) { v.y += e == both || e == theirs; }); }) ==
          Marks{{ours, p.pos}, {both, p.pos}, {theirs, p.pos}});
}

INDEX_CASE("agents' code: bytes of no field never count and stay as they were; of a type that names no field, every byte counts") {
    using padded::Bare;
    using padded::Gapped;
    struct Compiled {
        Compiled() {
            set_compiled_layouts([](std::string_view cxx_name) -> const TypeDesc* {
                static const TypeDesc bare = [] {
                    TypeDesc d;
                    d.name = "Bare";
                    d.size = sizeof(Bare);
                    d.align = alignof(Bare);
                    return d;
                }();
                return cxx_name == detail::cxx_name<Bare>() ? &bare : nullptr;
            });
        }
        ~Compiled() { set_compiled_layouts(nullptr); }
    } compiled;
    TwoProcesses p(ix, 100);
    const TypeId gapped = p.home->type<Gapped>(), bare = p.home->type<Bare>();
    const Id one = p.ids[60];
    for (Id e : p.ids) {
        p.home->set(e, Gapped{1, 2});
        p.home->set(e, Bare{1, 2});
    }
    take_marks(*p.home);
    // The same value, with other bytes where no field is.
    const auto refill = [](auto& v) {
        const uint8_t kind = v.kind;
        const double at = v.at;
        std::memset(static_cast<void*>(&v), 0xAB, sizeof(v));
        v.kind = kind;
        v.at = at;
    };
    const auto bytes = [&] {
        std::array<std::byte, sizeof(Gapped)> out;
        std::memcpy(out.data(), p.home->get<Gapped>(one), sizeof(Gapped));
        return out;
    };
    const auto before = bytes();
    CHECK(p.turn([&](World& w) { w.query<Gapped>().each([&](Id, Gapped& v) { refill(v); }); }).empty());
    CHECK(p.turn([&](World& w) {
        Gapped same = *w.get<Gapped>(one);
        refill(same);
        w.set(one, same);
    }).empty());
    CHECK(bytes() == before);
    CHECK(p.turn([&](World& w) {
        w.query<Gapped>().each([&](Id e, Gapped& v) {
            refill(v);
            if (e == one) v.at = 0.5;
        });
    }) == Marks{{one, gapped}});

    CHECK(p.turn([](World& w) { w.query<Bare>().each([](Id, Bare&) {}); }).empty());
    CHECK(p.turn([&](World& w) { w.query<Bare>().each([&](Id, Bare& v) { refill(v); }); }) == p.every(bare));
}

INDEX_CASE("agents' code: turn after turn, while the board process makes, deletes and rearranges entities") {
    TwoProcesses p(ix, 2500);
    World& home = *p.home;
    std::mt19937 random(1);
    const auto pick = [&] { return p.ids[random() % p.ids.size()]; };
    for (int round = 0; round < 200; ++round) {
        CAPTURE(round);
        for (int i = 0; i < 5; ++i) {
            const Id e = pick();
            switch (random() % 6) {
            case 0: p.make(); break;
            case 1:
                home.destroy(e);
                std::erase(p.ids, e);
                break;
            case 2: home.add<t::Frozen>(e); break;
            case 3: home.remove<t::Frozen>(e); break;
            case 4: home.set(e, t::Pos{float(random() % 9), 0}); break;
            default: home.write<t::Selected>(e)->by = uint32_t(random() % 9);
            }
        }
        home.step();
        std::set<std::pair<Id, TypeId>> chosen;
        for (TypeId t : {p.pos, p.pos, p.by}) chosen.insert({pick(), t});
        const uint64_t how = random() % 5;
        const Marks found = p.turn([&](World& w) {
            const auto alter = [&](Id e, t::Pos& v) { v.y += float(chosen.count({e, p.pos})); };
            switch (how) {
            case 0: w.query<t::Pos>().each(alter); break;
            case 1: w.query<t::Pos, const t::Selected>().each([&](Id e, t::Pos& v, const t::Selected&) { alter(e, v); }); break;
            case 2: w.query<t::Pos>().each_tracked([&](Id e, Mut<t::Pos> v) { alter(e, *v); }); break;
            case 3:
                w.query<t::Pos>().each_chunk([&](size_t n, const Id* ids, t::Pos* v) {
                    for (size_t i = 0; i < n; ++i) alter(ids[i], v[i]);
                });
                break;
            default:
                for (Id e : p.ids) alter(e, *w.write<t::Pos>(e));
            }
            w.query<t::Selected>().each([&](Id e, t::Selected& s) { s.by += uint32_t(chosen.count({e, p.by})); });
        });
        REQUIRE(found == Marks(chosen.begin(), chosen.end()));
    }
}

#if defined(__linux__)
TEST_CASE("changes: what another process writes in a shared arena is collected here, each value once") {
    void* addr = reinterpret_cast<void*>(uintptr_t(0x7c0000000000));
    const size_t reserve = size_t(1) << 32;
    int fd = -1;
    Arena* a = Arena::create_shared(reserve, addr, &fd);
    Store* store = Store::create(a, 0);
    a->root = store;
    {
        World w(store);
        std::vector<Id> ids;
        Marks expected;
        const TypeId pos = w.type<t::Pos>(), vel = w.type<t::Vel>(), sel = w.type<t::Selected>();
        for (uint32_t i = 0; i < 3 * kBlockRows; ++i) {
            ids.push_back(w.create());
            w.set(ids.back(), t::Pos{0, 0});
            if (i % 2) w.set(ids.back(), t::Vel{0, 0});
            if (i % 3 == 0) w.set(ids.back(), t::Selected{0});
            if (i % 2) expected.push_back({ids.back(), vel});
            if (i % 3 == 0) expected.push_back({ids.back(), sel});
        }
        expected.push_back({ids[2], pos});
        expected.push_back({ids[2 * kBlockRows + 5], pos});
        std::sort(expected.begin(), expected.end());
        take_marks(w);

        const pid_t pid = fork();
        if (pid == 0) {
            munmap(addr, reserve);
            Arena* b = Arena::attach(fd, addr, reserve);
            if (!b) _exit(3);
            World there(static_cast<Store*>(b->root));
            there.query<t::Vel>().each([](Id, t::Vel& v) { v.x = 7; });
            there.query<t::Selected>().each([](Id, t::Selected& by) { by.by = 7; });
            there.write<t::Pos>(ids[2])->x = 7;
            there.set(ids[2 * kBlockRows + 5], t::Pos{7, 0});
            _exit(0);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        REQUIRE(WIFEXITED(status));
        REQUIRE(WEXITSTATUS(status) == 0);
        CHECK(take_marks(w) == expected);
        CHECK(take_marks(w).empty());
        CHECK(w.get<t::Pos>(ids[2])->x == 7);
        CHECK(w.get<t::Vel>(ids[1])->x == 7);
        CHECK(w.get<t::Selected>(ids[3])->by == 7);
    }
    Arena::destroy(a);
    close(fd);
}

TEST_CASE("changes: a process that dies as it marks a block hides nothing written there afterwards") {
    void* addr = reinterpret_cast<void*>(uintptr_t(0x7c0000000000));
    int fd = -1;
    Arena* a = Arena::create_shared(size_t(1) << 32, addr, &fd);
    Store* s = Store::create(a, 0);
    {
        World w(s);
        const Id row = w.create(), next = w.create();
        for (Id e : {row, next}) {
            w.set(e, t::Pos{1, 2});
            w.set(e, t::Selected{1});
        }
        for (TypeId t : {w.type<t::Pos>(), w.type<t::Selected>()}) {
            CAPTURE(t);
            take_marks(w);
            uint64_t* const types = s->changed_types.data;
            // Whoever marks a type next dies there.
            s->changed_types.data = nullptr;
            const pid_t pid = fork();
            if (pid == 0) {
                std::signal(SIGSEGV, SIG_DFL);
                s->mark(row, t);
                _exit(0);
            }
            int status = 0;
            waitpid(pid, &status, 0);
            s->changed_types.data = types;
            REQUIRE(!(WIFEXITED(status) && WEXITSTATUS(status) == 0));
            s->mark(next, t);
            const Marks marks = take_marks(w);
            CHECK(std::find(marks.begin(), marks.end(), std::pair(next, t)) != marks.end());
        }
    }
    Arena::destroy(a);
    close(fd);
}

TEST_CASE("types: a process numbers 65,536 C++ component types and refuses the next with a clear message") {
    int said[2];
    REQUIRE(pipe(said) == 0);
    const pid_t pid = fork();
    if (pid == 0) {
        std::signal(SIGABRT, SIG_DFL);
        dup2(said[1], STDERR_FILENO);
        uint32_t last = 0;
        for (int i = 0; i < 65537; ++i) {
            last = detail::next_type_key();
            if (last == 65535) std::fputs("all numbered\n", stderr);
        }
        _exit(0);
    }
    close(said[1]);
    std::string text;
    char buf[256];
    for (ssize_t n; (n = read(said[0], buf, sizeof(buf))) > 0;) text.append(buf, size_t(n));
    close(said[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status));
    CHECK(text == "all numbered\ndavinci: fatal: more than 65536 C++ component types in one process\n");
}
#endif

TEST_CASE("types: a layout queued by its description takes no C++ type's number") {
    auto home = World::create(0, size_t(1) << 30);
    World w(&home->store());
    w.set_deferred(true);
    TypeDesc d;
    d.name = "t::Later";
    d.size = d.align = 4;
    d.fields = {{"v", 0, 4, 1, Scalar::F32}};
    const uint32_t before = detail::next_type_key();
    const TypeId first = w.component(d);
    d.name = "t::Latest";
    const TypeId second = w.component(d);
    CHECK(detail::next_type_key() == before + 1);
    CHECK(unbound(first));
    CHECK(unbound(second));
    CHECK(first != second);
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
    w->system(World::Phase::Publish, "last", [&](World& wd) {
        const auto ch = wd.step_changes();
        last.assign(ch.begin(), ch.end());
    });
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

TEST_CASE("observer rounds: a system in Observers runs once a round, after its observers and before its changes are collected") {
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    w->set(e, t::Pos{0, 0});
    w->step();
    std::vector<std::string> order;
    w->on<t::Hit>([&](World&, Id, const t::Hit& h) { order.push_back("hit " + std::to_string(int(h.force))); });
    w->on_set<t::Pos>([&](World&, Id, const t::Pos& p) { order.push_back("pos " + std::to_string(int(p.x))); });
    int rounds = 0;
    w->system(World::Phase::Observers, "round", [&](World& world) {
        order.push_back("round");
        // What the system changes and emits is heard in the next round.
        if (++rounds == 1) {
            world.write<t::Pos>(e)->x = 5;
            world.emit(e, t::Hit{2});
        }
    });
    w->emit(e, t::Hit{1});
    w->step();
    CHECK(order == std::vector<std::string>{"hit 1", "round", "pos 5", "hit 2", "round"});

    w->remove_system("round");
    order.clear();
    w->emit(e, t::Hit{3});
    w->step();
    CHECK(order == std::vector<std::string>{"hit 3"});
    CHECK(rounds == 2);
}

TEST_CASE("observer rounds: a system in Observers alone still gets its rounds") {
    auto w = test_world(0, size_t(1) << 30);
    int rounds = 0;
    w->system(World::Phase::Observers, "round", [&](World&) { ++rounds; });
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
    w->observe(World::Hears::Event, w->type<t::Hit>(), "raw hits", [&](World&, Id id, const void* d) {
        if (id == e) heard.push_back(static_cast<const t::Hit*>(d)->force);
    }, {});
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

namespace {
// Each entity an observer was told of, with the x of its Pos.
using Heard = std::vector<std::pair<Id, float>>;

// Entities whose Pos was there before the test's first step, each with its number as x.
struct Placed {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    std::vector<Id> ids;
    Heard heard;

    explicit Placed(int n) {
        for (int i = 0; i < n; ++i) ids.push_back(place(float(i)));
        w->step();
    }
    Id place(float x) {
        const Id id = w->create();
        w->set(id, t::Pos{x, 0});
        return id;
    }
    auto note() {
        return [this](World&, Id id, const t::Pos& p) { heard.push_back({id, p.x}); };
    }
    // What was heard in one more step.
    Heard step() {
        heard.clear();
        w->step();
        return heard;
    }
};
} // namespace

TEST_CASE("observers: a loop over 1,000 entities that changes one runs the observer once, and one that changes none doesn't run it") {
    Placed b(1000);
    World& w = *b.w;
    for (const Id id : b.ids) w.set(id, t::Selected{1});
    w.step();
    const Id one = b.ids[500];
    float to = 7;
    std::function<void(World&)> loop;
    SUBCASE("each") {
        loop = [&](World& wd) {
            wd.query<t::Pos>().each([&](Id id, t::Pos& p) {
                if (id == one) p.x = to;
            });
        };
    }
    SUBCASE("each, over a rare component too") {
        loop = [&](World& wd) {
            wd.query<t::Pos, const t::Selected>().each([&](Id id, t::Pos& p, const t::Selected&) {
                if (id == one) p.x = to;
            });
        };
    }
    SUBCASE("each_chunk") {
        loop = [&](World& wd) {
            wd.query<t::Pos>().each_chunk([&](size_t n, const Id* ids, t::Pos* p) {
                for (size_t i = 0; i < n; ++i)
                    if (ids[i] == one) p[i].x = to;
            });
        };
    }
    SUBCASE("each_tracked, writing to all") {
        loop = [&](World& wd) {
            wd.query<t::Pos>().each_tracked([&](Id id, Mut<t::Pos> p) { p->x = id == one ? to : p.get().x; });
        };
    }
    SUBCASE("a set of all") {
        loop = [&](World& wd) {
            for (const Id id : b.ids) wd.set(id, t::Pos{id == one ? to : wd.get<t::Pos>(id)->x, 0});
        };
    }
    w.system("loop", loop);
    w.on_set<t::Pos>("moved", b.note());
    int marked = 0;
    w.system(World::Phase::Publish, "marked", [&](World& wd) {
        marked = 0;
        for (const Change& c : wd.step_changes()) marked += c.type == wd.type<t::Pos>();
    });
    CHECK(b.step() == Heard{{one, 7}});
    CHECK(b.step().empty());
    to = 8;
    CHECK(b.step() == Heard{{one, 8}});
    // DaVinci's own loops still mark every row they visit, for saving and sending.
    CHECK(marked == 1000);
}

TEST_CASE("observers: what changes twice in one round is heard once, with the newest value, and what is back at its old value isn't heard") {
    Placed b(3);
    World& w = *b.w;
    w.on_set<t::Pos>("moved", b.note());
    w.system("first", [&](World& wd) {
        wd.write<t::Pos>(b.ids[0])->x = 5;
        wd.write<t::Pos>(b.ids[1])->x = 5;
    }, {}, Author{0, 7});
    w.system("second", [&](World& wd) {
        wd.write<t::Pos>(b.ids[0])->x = 6;
        wd.write<t::Pos>(b.ids[1])->x = 1;
    }, {}, Author{0, 8});
    CHECK(b.step() == Heard{{b.ids[0], 6}});
    CHECK(b.step().empty());
}

TEST_CASE("observers: a value that is new to its entity is heard, whatever was there before it; one that only moved to another row isn't") {
    Placed b(3);
    World& w = *b.w;
    w.on_set<t::Pos>("moved", b.note());
    w.remove<t::Pos>(b.ids[1]);
    CHECK(b.step().empty());
    w.set(b.ids[1], t::Pos{1, 0});
    CHECK(b.step() == Heard{{b.ids[1], 1}});
    w.destroy(b.ids[0]);
    CHECK(b.step().empty());
    w.query<t::Pos>().each([](Id, t::Pos&) {});
    CHECK(b.step().empty());
    const Id fresh = b.place(0);
    CHECK(b.step() == Heard{{fresh, 0}});
    // Deleted and back under its own id, as undo does it.
    w.destroy(b.ids[2]);
    REQUIRE(w.create_with_id(b.ids[2]));
    w.set(b.ids[2], t::Pos{2, 0});
    CHECK(b.step() == Heard{{b.ids[2], 2}});
}

TEST_CASE("observers: what an observer changes is heard in the next round, until the value stays the same") {
    Placed b(2);
    World& w = *b.w;
    w.on_set<t::Pos>("counts to 3", [&](World& wd, Id id, const t::Pos& p) {
        b.heard.push_back({id, p.x});
        wd.write<t::Pos>(id)->x = std::min(p.x + 1, 3.f);
    });
    const Id e = b.ids[0];
    w.write<t::Pos>(e)->x = 1;
    CHECK(b.step() == Heard{{e, 1}, {e, 2}, {e, 3}});
    CHECK(b.step().empty());
}

TEST_CASE("observers: what one makes is heard once beside another author's, and what goes on without end stops after 64 rounds") {
    Placed b(1);
    World& w = *b.w;
    w.on_set<t::Pos>("makes one", [&](World&, Id id, const t::Pos& p) {
        b.heard.push_back({id, p.x});
        if (p.x == 5) b.place(6);
    }, Existing::Skip, Author{0, 7});
    w.on_set<t::Pos>("another author's", [](World&, Id, const t::Pos&) {}, Existing::Skip, Author{0, 8});
    w.write<t::Pos>(b.ids[0])->x = 5;
    CHECK(b.step().size() == 2);
    CHECK(b.heard.back().second == 6);
    w.query<t::Pos>().each([](Id, t::Pos&) {});
    CHECK(b.step().empty());

    int added = 0;
    w.on_add<t::Vel>("goes on", [&](World& wd, Id) {
        ++added;
        wd.add<t::Vel>(wd.create());
    }, Existing::Skip, Author{0, 7});
    w.on_add<t::Vel>("another author's 2", [](World&, Id) {}, Existing::Skip, Author{0, 8});
    w.add<t::Vel>(b.ids[0]);
    w.step();
    CHECK(added == 64);
}

TEST_CASE("observers: one added late hears what is already there only when asked to, each entity once, and after that what happens") {
    Placed b(10);
    World& w = *b.w;
    std::vector<Id> added;
    const auto note_added = [&](World&, Id id) { added.push_back(id); };
    Existing existing = Existing::Skip;
    SUBCASE("not asked") {}
    SUBCASE("asked") { existing = also_existing; }
    SUBCASE("asked, beside observers that were there before") {
        existing = also_existing;
        w.on_set<t::Pos>("before", [](World&, Id, const t::Pos&) {});
        w.on_add<t::Pos>("before 2", [](World&, Id) {});
    }
    // In the step it comes in, one entity is new, one has changed and all were visited.
    Id fresh;
    w.system("busy", [&](World& wd) {
        fresh = b.place(10);
        wd.query<t::Pos>().each([&](Id id, t::Pos& p) {
            if (id == b.ids[3]) p.x = 33;
        });
    }, once());
    w.system("adds", [&](World& wd) {
        wd.on_set<t::Pos>("late", b.note(), existing);
        wd.on_add<t::Pos>("late 2", note_added, existing);
    }, once());
    Heard heard = b.step();
    std::sort(heard.begin(), heard.end());
    Heard all{{b.ids[3], 33}, {fresh, 10}};
    std::set<Id> everyone{b.ids.begin(), b.ids.end()};
    everyone.insert(fresh);
    for (int i = 0; i < 10; ++i)
        if (i != 3) all.push_back({b.ids[size_t(i)], float(i)});
    std::sort(all.begin(), all.end());
    CHECK(heard == (existing == also_existing ? all : Heard{}));
    CHECK(added.size() == (existing == also_existing ? 11 : 0));
    CHECK(std::set<Id>(added.begin(), added.end()) == (existing == also_existing ? everyone : std::set<Id>{}));

    added.clear();
    CHECK(b.step().empty());
    w.write<t::Pos>(b.ids[2])->x = 22;
    const Id next = b.place(5);
    CHECK(b.step() == Heard{{b.ids[2], 22}, {next, 5}});
    CHECK(added == std::vector<Id>{next});
}

TEST_CASE("observers: one whose author is switched off hears what is already there once the author is on again") {
    Placed b(3);
    World& w = *b.w;
    w.enable_author(7, false);
    w.on_set<t::Pos>("late", b.note(), also_existing, Author{0, 7});
    CHECK(b.step().empty());
    w.enable_author(7, true);
    CHECK(b.step().size() == 3);
    CHECK(b.step().empty());
}

TEST_CASE("observers: one on removed gets the last value, however the component went") {
    Placed b(4);
    World& w = *b.w;
    std::vector<uint32_t> deselected;
    int thawed = 0;
    w.set(b.ids[1], t::Selected{4});
    w.add<t::Frozen>(b.ids[1]);
    w.on_remove<t::Pos>("gone", b.note());
    w.on_remove<t::Selected>("deselected", [&](World&, Id, const t::Selected& s) { deselected.push_back(s.by); });
    w.on_remove<t::Frozen>("thawed", [&](World&, Id, const t::Frozen&) { ++thawed; });
    w.remove<t::Pos>(b.ids[0]);
    CHECK(b.step() == Heard{{b.ids[0], 0}});
    w.destroy(b.ids[1]);
    CHECK(b.step() == Heard{{b.ids[1], 1}});
    CHECK(deselected == std::vector<uint32_t>{4});
    CHECK(thawed == 1);

    // Changed, or made, in the step it goes.
    w.write<t::Pos>(b.ids[2])->x = 20;
    w.remove<t::Pos>(b.ids[2]);
    const Id brief = b.place(30);
    w.destroy(brief);
    CHECK(b.step() == Heard{{b.ids[2], 20}, {brief, 30}});

    // Twice in a step, from inside a loop.
    w.system("leave", [&](World& wd) {
        wd.query<const t::Pos>().each([&](Id id, const t::Pos&) {
            wd.remove<t::Pos>(id);
            wd.set(id, t::Pos{40, 0});
            wd.destroy(id);
        });
    }, once());
    CHECK(b.step() == Heard{{b.ids[3], 3}, {b.ids[3], 40}});
    CHECK(b.step().empty());
}

TEST_CASE("observers: a last value stays as it is while its observers remove more and add observers") {
    Placed b(40);
    World& w = *b.w;
    w.on_remove<t::Pos>("deletes the next", [&](World& wd, Id id, const t::Pos& p) {
        if (p.x < 39) wd.destroy(b.ids[size_t(p.x) + 1]);
        wd.on_add<t::Vel>([](World&, Id) {});
        b.heard.push_back({id, p.x});
    }, Author{0, 7});
    w.on_remove<t::Pos>("of another author", b.note(), Author{0, 8});
    w.destroy(b.ids[0]);
    Heard all;
    for (int i = 0; i < 40; ++i) all.insert(all.end(), 2, {b.ids[size_t(i)], float(i)});
    CHECK(b.step() == all);
}

TEST_CASE("observers: added and removed are heard in the order they happened") {
    auto w = test_world(0, size_t(1) << 30);
    std::vector<std::string> order;
    w->on_add<t::Pos>("added", [&](World&, Id) { order.push_back("added"); });
    w->on_remove<t::Pos>("removed", [&](World&, Id, const t::Pos& p) { order.push_back("removed " + std::to_string(int(p.x))); });
    const Id e = w->create();
    w->set(e, t::Pos{1, 0});
    w->remove<t::Pos>(e);
    w->set(e, t::Pos{2, 0});
    w->step();
    CHECK(order == std::vector<std::string>{"added", "removed 1", "added"});
}

TEST_CASE("observers: one of an entity hears only that entity and goes away with it") {
    Placed b(2);
    World& w = *b.w;
    const Id button = b.ids[0], other = b.ids[1];
    std::vector<std::string> order;
    const auto note = [&](const std::string& what, Id id) { order.push_back(what + (id == button ? "" : " of another")); };
    w.on<t::Hit>(button, "hit", [&](World&, Id id, const t::Hit&) { note("hit", id); });
    w.on_add<t::Vel>(button, "added", [&](World&, Id id) { note("added", id); });
    w.on_set<t::Pos>(button, "moved", [&](World&, Id id, const t::Pos& p) { note("moved to " + std::to_string(int(p.x)), id); }, also_existing);
    w.on_remove<t::Pos>(button, "removed", [&](World&, Id id, const t::Pos& p) { note("removed at " + std::to_string(int(p.x)), id); });
    w.step();
    CHECK(order == std::vector<std::string>{"moved to 0"});

    order.clear();
    for (const Id id : {other, button}) {
        w.emit(id, t::Hit{1});
        w.add<t::Vel>(id);
        w.write<t::Pos>(id)->x = 5;
    }
    w.step();
    CHECK(order == std::vector<std::string>{"added", "moved to 5", "hit"});

    // The button is deleted while its observers wait for their round.
    order.clear();
    w.system("deletes", [&](World& wd) {
        wd.emit(button, t::Hit{2});
        wd.write<t::Pos>(button)->x = 6;
        wd.destroy(button);
    }, once());
    w.step();
    CHECK(order == std::vector<std::string>{"removed at 6"});
    for (const char* name : {"hit", "added", "moved", "removed"}) CHECK_FALSE(w.has_observer(name));
    order.clear();
    w.emit(button, t::Hit{3});
    w.step();
    CHECK(order.empty());
}

TEST_CASE("systems: one of an entity is given it in the call and goes away with it") {
    Placed b(2);
    World& w = *b.w;
    const Id ball = b.ids[0];
    std::vector<Id> ran;
    const auto note = [&](World&, Id id) { ran.push_back(id); };
    Id going;
    w.system("deletes", [&](World& wd) {
        if (going) wd.destroy(going);
    });
    w.system(ball, "spin", note);
    w.system(ball, "in an hour", note, once_after(3600));
    w.step();
    CHECK(ran == std::vector<Id>{ball});
    CHECK(w.systems().at(1).entity == ball);
    CHECK(w.systems().at(0).entity == Id{});

    ran.clear();
    going = ball;
    w.step();
    CHECK(ran.empty());
    REQUIRE_FALSE(w.has_system("spin"));
    CHECK_FALSE(w.has_system("in an hour"));
    going = {};
    w.system(b.ids[1], "spin", note);
    w.step();
    CHECK(ran == std::vector<Id>{b.ids[1]});
}

TEST_CASE("observers: one that is removed while they run hears nothing more, also when it removes itself") {
    Placed b(1);
    World& w = *b.w;
    std::vector<std::string> order;
    w.on<t::Hit>("first", [&](World& wd, Id, const t::Hit&) {
        order.push_back("first");
        wd.remove_observer("first");
        wd.remove_observer("second");
    });
    w.on<t::Hit>("second", [&](World&, Id, const t::Hit&) { order.push_back("second"); });
    w.on<t::Hit>("third", [&](World&, Id, const t::Hit&) { order.push_back("third"); });
    w.emit(b.ids[0], t::Hit{1});
    w.emit(b.ids[0], t::Hit{2});
    w.step();
    CHECK(order == std::vector<std::string>{"first", "third", "third"});
    CHECK_FALSE(w.has_observer("first"));
    CHECK(w.has_observer("third"));

    // Its name is free, and what came before the new one isn't heard.
    w.on_set<t::Pos>("first", b.note());
    CHECK(b.step().empty());
    w.remove_observer("first");
    w.write<t::Pos>(b.ids[0])->x = 5;
    CHECK(b.step().empty());
    w.on_set<t::Pos>("first", b.note());
    CHECK(b.step().empty());
    w.write<t::Pos>(b.ids[0])->x = 6;
    CHECK(b.step() == Heard{{b.ids[0], 6}});
}

TEST_CASE("observers: those of a component this world can't bind yet hear its changes and removals once it can") {
    auto w = World::create(0, size_t(1) << 30);
    w->follow_registry(true);
    w->store().wire_mapped = true;
    w->on_error = [](const std::string&) {};
    std::vector<uint32_t> set, removed;
    w->on_set<Ping>("set", [&](World&, Id, const Ping& p) { set.push_back(p.n); });
    w->on_remove<Ping>("removed", [&](World&, Id, const Ping& p) { removed.push_back(p.n); });
    w->step();
    w->store().map_wire(w->store().register_type(describe<Ping>()), 40);
    w->rebind_types();
    const Id e = w->create();
    w->set(e, Ping{3});
    w->step();
    w->query<Ping>().each([](Id, Ping&) {});
    w->step();
    w->remove<Ping>(e);
    w->step();
    CHECK(set == std::vector<uint32_t>{3});
    CHECK(removed == std::vector<uint32_t>{3});
}

namespace {
using Phase = World::Phase;

// Systems that note when they ran.
struct Ran {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    std::vector<std::string> order;

    World::SystemFn note(const std::string& name) {
        return [this, name](World&) { order.push_back(name); };
    }
    std::vector<std::string> step() {
        order.clear();
        w->step();
        return order;
    }
};

using Names = std::vector<std::string>;
} // namespace

TEST_CASE("phases: Receive, Systems, Observers, Publish run in that order, each in the order of adding") {
    Ran b;
    b.w->system(Phase::Publish, "publish", b.note("publish"));
    b.w->system(Phase::Publish, "publish 2", b.note("publish 2"));
    b.w->system(Phase::Observers, "observers", b.note("observers"));
    b.w->system(Phase::Observers, "observers 2", b.note("observers 2"));
    b.w->system("systems", b.note("systems"));
    b.w->system(Phase::Systems, "systems 2", b.note("systems 2"));
    b.w->system(Phase::Receive, "receive", b.note("receive"));
    b.w->system(Phase::Receive, "receive 2", b.note("receive 2"));
    CHECK(b.step() == Names{"receive", "receive 2", "systems", "systems 2", "observers", "observers 2", "publish", "publish 2"});
}

TEST_CASE("phases: a system placed before or after another joins that one's phase; beside a name that is not there it goes last or first in Systems") {
    Ran b;
    b.w->system("systems", b.note("systems"));
    b.w->system(Phase::Publish, "publish", b.note("publish"));
    b.w->system(Phase::Receive, "receive", b.note("receive"));
    b.w->system_before("publish", "before publish", b.note("before publish"));
    b.w->system_after("receive", "after receive", b.note("after receive"));
    b.w->system_before("gone", "last", b.note("last"));
    b.w->system_after("gone", "first", b.note("first"));
    CHECK(b.step() == Names{"receive", "after receive", "first", "systems", "last", "before publish", "publish"});
}

TEST_CASE("phases: a change made in Publish goes out with the next step, once, with its author") {
    auto w = test_world(0, size_t(1) << 30);
    const Id e = w->create();
    w->set(e, t::Pos{0, 0});
    w->step();
    Id made;
    w->system(Phase::Publish, "late", [&](World& wd) {
        if (made) return;
        wd.write<t::Pos>(e)->x = 5;
        made = wd.create(e);
    }, Author{0, 7});
    std::vector<std::vector<Change>> changes;
    std::vector<std::vector<LoggedOp>> ops;
    w->system(Phase::Publish, "out", [&](World& wd) {
        const auto c = wd.step_changes();
        const auto o = wd.step_ops();
        changes.emplace_back(c.begin(), c.end());
        ops.emplace_back(o.begin(), o.end());
    });
    for (int i = 0; i < 3; ++i) w->step();
    CHECK(changes[0].empty());
    CHECK(ops[0].empty());
    REQUIRE(changes[1].size() == 1);
    CHECK(changes[1][0].id == e);
    CHECK(changes[1][0].author == Author{0, 7});
    REQUIRE(ops[1].size() == 1);
    CHECK(ops[1][0].op.id == made);
    CHECK(ops[1][0].author == Author{0, 7});
    CHECK(changes[2].empty());
    CHECK(ops[2].empty());
}

TEST_CASE("phases: each change keeps its author, whichever phase its system is in") {
    auto w = test_world(0, size_t(1) << 30);
    std::map<uint64_t, uint16_t> by;
    const auto writer = [&](Phase phase, const std::string& name, uint16_t agent) {
        const Id e = w->create();
        w->set(e, t::Pos{0, 0});
        by[e.v] = agent;
        w->system(phase, name, [e](World& wd) {
            if (wd.get<t::Pos>(e)->x < 1) wd.write<t::Pos>(e)->x += 1;
        }, Author{0, agent});
    };
    writer(Phase::Receive, "receive", 1);
    writer(Phase::Systems, "systems", 2);
    writer(Phase::Observers, "observers", 3);
    writer(Phase::Publish, "publish", 4);
    std::map<uint64_t, uint16_t> last;
    w->system(Phase::Publish, "out", [&](World& wd) {
        for (const Change& c : wd.step_changes()) last[c.id.v] = c.author.agent;
    });
    w->step();
    w->step();
    CHECK(last == by);
    CHECK(w->author() == Author{});
}

TEST_CASE("phases: an agent's system runs after a library system added later, and system_before keeps its place") {
    Ran b;
    b.w->system("ours", b.note("ours"));
    b.w->agent_system("agent", b.note("agent"), Author{0, 7});
    b.w->system_before("ours", "agent before ours", b.note("agent before ours"), Author{0, 7});
    b.w->agent_system("agent 2", b.note("agent 2"));
    b.w->system("ours later", b.note("ours later"));
    b.w->system_before("gone", "ours last", b.note("ours last"));
    CHECK(b.step() == Names{"agent before ours", "ours", "ours later", "ours last", "agent", "agent 2"});
    b.w->system_after("agent", "beside agent", b.note("beside agent"));
    b.w->system("ours latest", b.note("ours latest"));
    CHECK(b.step() == Names{"agent before ours", "ours", "ours later", "ours last", "ours latest", "agent", "beside agent", "agent 2"});
}

TEST_CASE("phases: a system added in Receive runs in that step's Systems, and a removed one doesn't run again in the step") {
    Ran b;
    b.w->system("changes the list", [&](World& w) {
        b.order.push_back("changes the list");
        w.remove_system("next");
        if (!w.has_system("next step's")) w.system("next step's", b.note("next step's"));
    });
    b.w->system("next", b.note("next"));
    b.w->system("gone", b.note("gone"));
    b.w->system(Phase::Receive, "receive", [&](World& w) {
        b.order.push_back("receive");
        w.remove_system("gone");
        if (!w.has_system("added")) w.system("added", b.note("added"));
    });
    CHECK(b.step() == Names{"receive", "changes the list", "added"});
    CHECK(b.step() == Names{"receive", "changes the list", "added", "next step's"});
}

namespace {
// Systems that note in which step they ran, in a world whose root says how many steps a second it makes.
struct Clocked {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    Id root = w->create();
    int step = 0;
    std::map<std::string, std::vector<int>> ran;

    explicit Clocked(float hz) {
        w->add<Root>(root);
        w->set(root, StepRate{hz});
    }
    World::SystemFn note(const std::string& name) {
        return [this, name](World&) { ran[name].push_back(step); };
    }
    void steps(int n) {
        for (int i = 0; i < n; ++i, ++step) w->step();
    }
};

std::vector<int> each(int gap, int last) {
    std::vector<int> out;
    for (int at = gap; at <= last; at += gap) out.push_back(at);
    return out;
}
} // namespace

TEST_CASE("how often: every step, once, every N seconds and once after N seconds run exactly as often, at 60 and at 120 steps a second") {
    for (const int hz : {60, 120}) {
        CAPTURE(hz);
        Clocked c{float(hz)};
        c.w->system("always", c.note("always"));
        c.w->system("first", c.note("first"), once());
        c.w->system("seconds", c.note("seconds"), every(1));
        c.w->system("later", c.note("later"), once_after(2));
        c.w->system(Phase::Receive, "halves", c.note("halves"), every(0.5));
        c.w->system(Phase::Publish, "minutes", c.note("minutes"), every(60));
        c.steps(10 * hz + 1);
        CHECK(c.ran["always"].size() == size_t(10 * hz + 1));
        CHECK(c.ran["first"] == std::vector<int>{0});
        CHECK(c.ran["seconds"] == each(hz, 10 * hz));
        CHECK(c.ran["later"] == std::vector<int>{2 * hz});
        CHECK(c.ran["halves"] == each(hz / 2, 10 * hz));
        CHECK(c.ran["minutes"].empty());
    }
}

TEST_CASE("how often: a system that couldn't run when it was due runs once when it can, and isn't caught up") {
    Clocked c{60};
    c.w->system("clock", c.note("clock"), every(1));
    c.w->enable_system("clock", false);
    c.steps(300);
    CHECK(c.ran["clock"].empty());
    c.w->enable_system("clock", true);
    c.steps(61);
    CHECK(c.ran["clock"] == std::vector<int>{300, 360});
}

TEST_CASE("how often: set_how_often counts from then on, and a board that steps at another rate counts its seconds with it") {
    Clocked c{60};
    c.w->system("clock", c.note("clock"), every(1));
    c.steps(90);
    c.w->set_how_often("clock", every(2));
    CHECK(c.w->how_often("clock") == every(2));
    c.steps(121);
    CHECK(c.ran["clock"] == std::vector<int>{60, 210});
    c.w->set(c.root, StepRate{30});
    c.steps(60);
    CHECK(c.ran["clock"] == std::vector<int>{60, 210, 270});
    c.w->set_how_often("clock", HowOften{});
    c.steps(3);
    CHECK(c.ran["clock"].size() == 6);
}

TEST_CASE("how often: on an iPad, which steps with its display, every second is once a second at 120 frames a second, at 60, after that changed and after a pause") {
    auto w = test_world(5, size_t(1) << 30);
    w->follow_registry(true);
    double now = 1000;
    std::vector<double> ran;
    w->system("clock", [&](World&) { ran.push_back(now); }, every(1));
    // A frame that isn't drawn gives no time, and its step counts all the same.
    const auto steps = [&](int hz, int n, int drawn_each) {
        for (int i = 0; i < n; ++i) {
            now += 1.0 / hz;
            w->step();
            if (i % drawn_each == 0) w->shown_at(now);
        }
    };
    for (const int drawn_each : {1, 2})
        for (const int hz : {120, 60, 120}) {
            CAPTURE(hz);
            CAPTURE(drawn_each);
            steps(hz, 2 * hz, drawn_each);
            ran.clear();
            steps(hz, 4 * hz, drawn_each);
            REQUIRE(ran.size() >= 3);
            for (size_t i = 1; i < ran.size(); ++i) CHECK(ran[i] - ran[i - 1] == doctest::Approx(1).epsilon(0.02));
            now += 3600;
        }
}

TEST_CASE("how often: on an iPad, the time it was away is no part of how long its steps take") {
    auto w = test_world(5, size_t(1) << 30);
    w->follow_registry(true);
    double now = 1000;
    const auto frame = [&] {
        now += 1.0 / 120;
        w->step();
        w->shown_at(now);
    };
    for (int i = 0; i < 10; ++i) frame();
    // Left, it steps on without frames until its changes are saved.
    for (int i = 0; i < 40; ++i) w->step();
    now += 2;
    w->skip_time();
    for (int i = 0; i < 3; ++i) {
        frame();
        CHECK(w->usual_step_seconds() == doctest::Approx(1.0 / 120));
    }
}

TEST_CASE("how often: a system put back with the step it counts from runs when it would have, and systems_version goes up when that step changes") {
    Clocked c{60};
    c.w->system("clock", c.note("clock"), every(1));
    const uint64_t version = c.w->systems_version();
    c.steps(60);
    CHECK(c.w->systems_version() == version);
    c.steps(1);
    CHECK(c.w->systems_version() > version);
    const uint64_t from = c.w->counts_from("clock");
    c.w->remove_system("clock");
    c.steps(30);
    c.w->system("clock", c.note("clock"), every(1));
    c.w->set_counts_from("clock", from);
    c.steps(60);
    CHECK(c.ran["clock"] == std::vector<int>{60, 120});
}

TEST_CASE("how often: a system that ran once is removed and its name is free, in every phase") {
    Ran b;
    b.w->system(Phase::Receive, "receive", b.note("receive"), once());
    b.w->system("systems", b.note("systems"), once());
    b.w->system(Phase::Observers, "observers", b.note("observers"), once());
    b.w->system(Phase::Publish, "publish", b.note("publish"), once());
    CHECK(b.step() == Names{"receive", "systems", "observers", "publish"});
    for (const char* name : {"receive", "systems", "observers", "publish"}) CHECK_FALSE(b.w->has_system(name));
    CHECK(b.step().empty());
    b.w->system("systems", b.note("again"), once());
    CHECK(b.step() == Names{"again"});
    // One that asks for more turns while it runs stays.
    b.w->system("goes on", [&](World& w) {
        b.order.push_back("goes on");
        w.set_how_often("goes on", HowOften{});
    }, once());
    CHECK(b.step() == Names{"goes on"});
    CHECK(b.step() == Names{"goes on"});
}

TEST_CASE("systems: replaced code keeps the system's place, how often it runs, its author and whether it is on") {
    Clocked c{60};
    std::vector<std::string> order;
    const auto say = [&](const std::string& what) { return [&order, what](World&) { order.push_back(what); }; };
    c.w->system("before", say("before"));
    c.w->system("clock", say("old"), every(1), Author{0, 7});
    c.w->system("after", say("after"));
    c.steps(30);
    c.w->replace_system("clock", say("new"));
    order.clear();
    c.steps(30);
    CHECK(std::count(order.begin(), order.end(), "new") == 0);
    order.clear();
    c.steps(1);
    CHECK(order == std::vector<std::string>{"before", "new", "after"});
    CHECK(c.w->systems().at(1) == World::SystemInfo{"clock", Phase::Systems, every(1), true, true, Author{0, 7}, false});
    c.w->enable_system("clock", false);
    c.w->replace_system("clock", say("newest"));
    order.clear();
    c.steps(120);
    CHECK(std::count(order.begin(), order.end(), "newest") == 0);
}

TEST_CASE("systems: one replaced and then removed or switched off by an earlier one doesn't run in that step any more; code can replace itself") {
    Ran b;
    std::function<void(World&)> change;
    b.w->system("changes", [&](World& w) {
        if (const auto now = std::exchange(change, nullptr)) now(w);
    });
    b.w->system("next", b.note("old"));
    b.w->system("last", b.note("last"));
    SUBCASE("removed") {
        change = [&](World& w) {
            w.replace_system("next", b.note("new"));
            w.remove_system("next");
        };
        CHECK(b.step() == Names{"last"});
        CHECK(b.step() == Names{"last"});
    }
    SUBCASE("switched off") {
        change = [&](World& w) {
            w.replace_system("next", b.note("new"));
            w.enable_system("next", false);
        };
        CHECK(b.step() == Names{"last"});
        b.w->enable_system("next", true);
        CHECK(b.step() == Names{"new", "last"});
    }
    SUBCASE("itself, while it runs") {
        b.w->replace_system("next", [&, said = std::string("replaced itself")](World& w) {
            w.replace_system("next", b.note("new"));
            b.order.push_back(said);
        });
        CHECK(b.step() == Names{"replaced itself", "last"});
        CHECK(b.step() == Names{"new", "last"});
    }
}

TEST_CASE("authors: everything with one author goes off and on together, its observers too, and what it adds meanwhile") {
    Ran b;
    World& w = *b.w;
    const Id e = w.create();
    w.set(e, t::Pos{0, 0});
    w.step();
    const Author seven{0, 7}, eight{0, 8};
    w.system("ours", b.note("ours"));
    w.system("7", b.note("7"), seven);
    w.system("7 off by itself", b.note("7 off by itself"), seven);
    w.system("8", b.note("8"), eight);
    w.enable_system("7 off by itself", false);
    w.on<t::Hit>("7 hears", [&](World&, Id, const t::Hit&) { b.order.push_back("7 hears"); }, seven);
    w.on<t::Hit>("8 hears", [&](World&, Id, const t::Hit&) { b.order.push_back("8 hears"); }, eight);
    w.on_set<t::Pos>([&](World&, Id, const t::Pos&) { b.order.push_back("7 sees"); }, seven);
    w.on_add<t::Vel>([&](World&, Id) { b.order.push_back("7 sees more"); }, seven);
    const auto step = [&] {
        w.emit(e, t::Hit{1});
        w.write<t::Pos>(e)->x += 1;
        w.remove<t::Vel>(e);
        w.add<t::Vel>(e);
        return b.step();
    };
    const Names all{"ours", "7", "8", "7 sees more", "7 sees", "7 hears", "8 hears"};
    CHECK(step() == all);

    w.enable_author(7, false);
    CHECK_FALSE(w.author_enabled(7));
    CHECK(w.authors_off() == std::vector<uint16_t>{7});
    w.system("7 later", b.note("7 later"), seven);
    CHECK(step() == Names{"ours", "8", "8 hears"});

    w.enable_author(7, true);
    CHECK(step() == Names{"ours", "7", "8", "7 later", "7 sees more", "7 sees", "7 hears", "8 hears"});
}

TEST_CASE("authors: 0 is DaVinci itself and can't be switched off") {
    Ran b;
    std::vector<std::string> said;
    b.w->on_error = [&](const std::string& what) { said.push_back(what); };
    b.w->system("ours", b.note("ours"));
    b.w->enable_author(0, false);
    CHECK(said.size() == 1);
    CHECK(b.step() == Names{"ours"});
}

TEST_CASE("systems: the list covers the four phases in the order a step runs them, with how often, on or off, author and crashed") {
    auto w = test_world(0, size_t(1) << 30);
    const auto nothing = [](World&) {};
    w->system(Phase::Publish, "publish", nothing, every(2), Author{0, 3});
    w->system("systems", nothing, once_after(5));
    w->agent_system("agent's", nothing, every(1), Author{0, 7});
    w->system(Phase::Observers, "observers", nothing);
    w->system(Phase::Receive, "receive", nothing, once());
    w->system_before("systems", "before", nothing, every(3), Author{0, 8});
    w->system_after("systems", "after", nothing, every(4));
    w->enable_system("before", false);
    w->enable_author(7, false);
    w->set_crashed("agent's", true);
    using Info = World::SystemInfo;
    const std::vector<Info> expected = {
        {"receive", Phase::Receive, once(), true, true, Author{}, false},
        {"before", Phase::Systems, every(3), false, true, Author{0, 8}, false},
        {"systems", Phase::Systems, once_after(5), true, true, Author{}, false},
        {"after", Phase::Systems, every(4), true, true, Author{}, false},
        {"agent's", Phase::Systems, every(1), true, false, Author{0, 7}, true},
        {"observers", Phase::Observers, HowOften{}, true, true, Author{}, false},
        {"publish", Phase::Publish, every(2), true, true, Author{0, 3}, false},
    };
    CHECK((w->systems() == expected));

    const uint64_t version = w->systems_version();
    w->query<const t::Pos>().count();
    CHECK(w->systems_version() == version);
    w->set_how_often("after", every(5));
    CHECK(w->systems_version() > version);
}

TEST_CASE("systems: one of DaVinci's own that an agent replaced is the agent's: while its code can't run nothing runs in its place, and the step goes on") {
    Ran b;
    World& w = *b.w;
    w.system("first", b.note("first"));
    w.system("ink", b.note("our ink"));
    w.system("last", b.note("last"));
    bool ready = true;
    w.replace_system("ink", [&](World& wd) { ready ? b.order.push_back("agent's ink") : wd.still_due(); }, Author{0, 7});
    CHECK(b.step() == Names{"first", "agent's ink", "last"});
    CHECK(w.systems().at(1).author == Author{0, 7});

    ready = false;
    CHECK(b.step() == Names{"first", "last"});
    ready = true;
    w.set_crashed("ink", true);
    CHECK(b.step() == Names{"first", "last"});
    // Corrected code runs, also after a crash.
    w.replace_system("ink", b.note("corrected ink"), Author{0, 7});
    CHECK(b.step() == Names{"first", "corrected ink", "last"});
    w.enable_author(7, false);
    CHECK(b.step() == Names{"first", "last"});
    w.enable_author(7, true);
    CHECK(b.step() == Names{"first", "corrected ink", "last"});
}

TEST_CASE("systems: one of DaVinci's own that an agent replaced to run once is gone after it ran, and its name is free") {
    Clocked c{60};
    World& w = *c.w;
    w.system("clock", c.note("ours"), every(1));
    bool ready = false;
    w.replace_system("clock", [&](World& wd) { ready ? c.ran["agent's"].push_back(c.step) : wd.still_due(); }, Author{0, 7});
    w.set_how_often("clock", once());
    c.steps(2);
    ready = true;
    c.steps(61);
    CHECK(c.ran["agent's"] == std::vector<int>{2});
    CHECK(c.ran["ours"].empty());
    CHECK_FALSE(w.has_system("clock"));
}

TEST_CASE("systems: new code for a system whose turn is still to come runs in the same step, and for one that ran in the next") {
    Ran b;
    b.w->system("first", b.note("first"));
    b.w->system("changes", [&](World& w) {
        w.replace_system("first", b.note("new first"));
        w.replace_system("last", b.note("new last"));
    });
    b.w->system("last", b.note("last"));
    CHECK(b.step() == Names{"first", "new last"});
    CHECK(b.step() == Names{"new first", "new last"});
}

TEST_CASE("how often: a system that says it is still due runs again in the next step, and only then counts as run") {
    Clocked c{60};
    int away = 5;
    c.w->system("clock", [&](World& w) {
        if (away-- > 0) return w.still_due();
        c.ran["clock"].push_back(c.step);
    }, every(1));
    c.w->system("first", [&](World& w) {
        if (c.step < 3) return w.still_due();
        c.ran["first"].push_back(c.step);
    }, once());
    c.steps(126);
    CHECK(c.ran["clock"] == std::vector<int>{65, 125});
    CHECK(c.ran["first"] == std::vector<int>{3});
    CHECK_FALSE(c.w->has_system("first"));
}

// Starts with values of its own, not with zeros.
namespace defaults_test {
struct Ball {
    float r = 5;
    uint32_t n = 3;
};
struct Mark {
    uint32_t by = 7;
};
} // namespace defaults_test
DV_FIELDS(defaults_test::Ball, r, n)
DV_FIELDS(defaults_test::Mark, by)
DV_SPARSE(defaults_test::Mark)

INDEX_CASE("add: a component starts from its type's own defaults, in a table and sparse, and one that is there keeps its value") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const Id e = w->create();
    w->add<defaults_test::Ball>(e);
    w->add<defaults_test::Mark>(e);
    w->add<t::Pos>(e);
    CHECK(w->get<defaults_test::Ball>(e)->r == 5);
    CHECK(w->get<defaults_test::Ball>(e)->n == 3);
    CHECK(w->get<defaults_test::Mark>(e)->by == 7);
    CHECK(w->get<t::Pos>(e)->x == 0);
    w->write<defaults_test::Ball>(e)->r = 1;
    w->add<defaults_test::Ball>(e);
    CHECK(w->get<defaults_test::Ball>(e)->r == 1);
}

INDEX_CASE("try_write: writes a component that is there and marks it; without the component, or the entity, there is nothing to write") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const Id e = w->create();
    w->set(e, t::Pos{1, 1});
    w->set(e, t::Selected{1});
    w->step();
    if (auto p = w->try_write<t::Pos>(e)) p->x = 5;
    if (auto s = w->try_write<t::Selected>(e)) s->by = 6;
    CHECK(w->get<t::Pos>(e)->x == 5);
    CHECK(w->get<t::Selected>(e)->by == 6);
    CHECK(w->step_changes().size() == 2);
    CHECK_FALSE(bool(w->try_write<t::Vel>(e)));
    CHECK_FALSE(bool(w->try_write<t::Vel>(Id{})));
    w->destroy(e);
    CHECK_FALSE(bool(w->try_write<t::Pos>(e)));
    CHECK_FALSE(bool(w->try_write<t::Selected>(e)));
}

INDEX_CASE("single: the one entity with a component; none if there are none or several") {
    auto w = make_world(0, size_t(1) << 30, ix);
    const Id e = w->create(), other = w->create();
    CHECK_FALSE(w->single<t::Selected>());
    w->set(e, t::Selected{1});
    w->set(e, t::Pos{});
    CHECK(w->single<t::Selected>() == e);
    CHECK(w->single<t::Pos>() == e);
    w->set(other, t::Selected{2});
    w->set(other, t::Pos{});
    CHECK_FALSE(w->single<t::Selected>());
    CHECK_FALSE(w->single<t::Pos>());
    w->destroy(e);
    CHECK(w->single<t::Selected>() == other);
    CHECK(w->single<t::Pos>() == other);
}

TEST_CASE("step_seconds: the measured time from one step to the next, the same for every system of a step") {
    auto w = test_world(0, size_t(1) << 30);
    std::vector<double> first, last;
    w->system(Phase::Receive, "first", [&](World& wd) { first.push_back(wd.step_seconds()); });
    w->system(Phase::Publish, "last", [&](World& wd) { last.push_back(wd.step_seconds()); });
    const auto began = std::chrono::steady_clock::now();
    w->step();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    w->step();
    w->step();
    const double all = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    CHECK(first == last);
    REQUIRE(first.size() == 3);
    CHECK(first[0] == 0);
    CHECK(first[1] >= 0.03);
    CHECK(first[2] > 0);
    CHECK(first[1] + first[2] <= all);
}

TEST_CASE("step_seconds: in the first step after the machine was away no time has passed, and a step that was only slow says how long it took") {
    auto w = test_world(0, size_t(1) << 30);
    const auto wait = [] { std::this_thread::sleep_for(std::chrono::milliseconds(30)); };
    w->step();
    wait();
    w->step();
    CHECK(w->step_seconds() >= 0.03);
    wait();
    w->skip_time();
    w->step();
    CHECK(w->step_seconds() == 0);
    wait();
    w->step();
    CHECK(w->step_seconds() >= 0.03);
}

TEST_CASE("describe: an entity's components and values as text") {
    auto w = test_world(0, size_t(1) << 30);
    register_framework(*w);
    const Id e = w->create(), target = w->create();
    CHECK(describe(*w, e).empty());
    w->set(e, t::Vel{0, 2.5f});
    w->set(e, t::Link{target, {}});
    w->add<t::Frozen>(e);
    w->set(e, t::Selected{4});
    Placement p;
    p.pos = {100, 50, 0};
    w->set(e, p);
    const std::string text = describe(*w, e);
    const auto says = [&](const std::string& what) { return text.find(what) != std::string::npos; };
    INFO(text);
    CHECK(says("Vel{x 0, y 2.5}"));
    CHECK(says("Selected{by 4}"));
    CHECK(says("Frozen"));
    CHECK(says("Placement{pos 100 50 0, rot 0 0 0 1, scale 1 1 1, layer 0"));
    CHECK(says("Link{target " + std::to_string(target.v)));
    w->destroy(e);
    CHECK(describe(*w, e).find("{") == std::string::npos);
}

TEST_CASE("copy: an entity made in the same loop keeps its parent when it is copied there") {
    auto w = test_world(0, size_t(1) << 30);
    const Id parent = w->create();
    w->set(parent, t::Pos{1, 1});
    Id twin, moved;
    w->query<const t::Pos>().each([&](Id id, const t::Pos&) {
        const Id made = w->create(id);
        twin = w->copy(made);
        w->set_parent(made, Id{});
        moved = w->copy(made);
    });
    REQUIRE(w->alive(twin));
    CHECK(w->parent(twin) == parent);
    CHECK_FALSE(w->parent(moved));
}

namespace {
Names library_of(const World& w, bool running) {
    Names out;
    for (const World::LibraryInfo& s : w.library())
        if (s.runs == running) out.push_back(s.name);
    return out;
}
} // namespace

TEST_CASE("library: a system of DaVinci's that was stopped stays in it, and starts at its place there as DaVinci adds it") {
    Ran b;
    World& w = *b.w;
    w.system("first", b.note("first"));
    w.system("ink", b.note("ink"));
    w.system("last", b.note("last"));
    w.agent_system("agent's", b.note("agent's"), Author{0, 7});
    CHECK(library_of(w, true) == Names{"first", "ink", "last"});
    w.set_how_often("ink", every(9));
    w.enable_system("ink", false);
    w.stop_system("ink");
    CHECK_FALSE(w.has_system("ink"));
    CHECK(w.systems().size() == 3);
    CHECK(library_of(w, false) == Names{"ink"});
    CHECK(b.step() == Names{"first", "last", "agent's"});
    // DaVinci's own code can add it again meanwhile, and goes on placing systems beside it.
    w.system("ink", b.note("newer ink"));
    w.system_after("ink", "beside ink", b.note("beside ink"));
    CHECK(b.step() == Names{"first", "beside ink", "last", "agent's"});

    CHECK(w.system("ink"));
    CHECK(b.step() == Names{"first", "newer ink", "beside ink", "last", "agent's"});
    CHECK(library_of(w, false).empty());
    CHECK_FALSE(w.system("ink"));
    CHECK_FALSE(w.system("nobody"));
    w.stop_system("agent's");
    CHECK_FALSE(w.system("agent's"));
    w.remove_system("ink");
    CHECK(library_of(w, true) == Names{"first", "beside ink", "last"});
    CHECK_FALSE(w.system("ink"));
}

TEST_CASE("library: one that an agent replaced is in it stopped, and nothing of it comes back when the agent's goes") {
    Ran b;
    World& w = *b.w;
    w.system("first", b.note("first"));
    w.system("ink", b.note("ink"), every(9));
    w.system("last", b.note("last"));
    CHECK(w.replace_system("ink", b.note("agent's ink"), Author{0, 7}));
    CHECK(w.how_often("ink") == every(9));
    CHECK(library_of(w, false) == Names{"ink"});
    CHECK_FALSE(w.system("ink"));
    w.set_how_often("ink", HowOften{});
    CHECK(b.step() == Names{"first", "agent's ink", "last"});
    // DaVinci's code can take its own away and add it again, and the agent's goes on.
    w.remove_system("ink");
    w.system_after("first", "ink", b.note("ink"));
    CHECK(b.step() == Names{"first", "agent's ink", "last"});
    w.stop_system("ink");
    CHECK(b.step() == Names{"first", "last"});
    CHECK(library_of(w, false) == Names{"ink"});
    CHECK(w.system("ink"));
    CHECK(b.step() == Names{"first", "ink", "last"});
    CHECK_FALSE(w.replace_system("nobody", b.note("nobody"), Author{0, 7}));
}

TEST_CASE("library: a name that is stopped before DaVinci adds it is there stopped, and an agent's system keeps a name DaVinci adds later") {
    Ran b;
    World& w = *b.w;
    w.stop_system("late");
    w.system("late", b.note("late"));
    w.agent_system("new", b.note("agent's new"), Author{0, 7});
    w.system("new", b.note("new"));
    CHECK(b.step() == Names{"agent's new"});
    CHECK(library_of(w, false) == Names{"late", "new"});
    CHECK(w.stopped_systems() == std::vector<std::string>{"late"});
    CHECK(w.system("late"));
    CHECK(w.stopped_systems().empty());
    CHECK(b.step() == Names{"late", "agent's new"});
}

TEST_CASE("library: an observer of DaVinci's is stopped and started by name too, also beside a system of the same name") {
    Ran b;
    World& w = *b.w;
    const Id e = w.create();
    const auto step = [&] {
        w.emit(e, t::Hit{1});
        return b.step();
    };
    w.system("pairing", b.note("system"));
    w.on<t::Hit>("pairing", [&](World&, Id, const t::Hit&) { b.order.push_back("observer"); });
    CHECK(step() == Names{"system", "observer"});
    w.stop_observer("pairing");
    CHECK_FALSE(w.has_observer("pairing"));
    CHECK(w.has_system("pairing"));
    CHECK(step() == Names{"system"});
    CHECK(w.stopped_observers() == std::vector<std::string>{"pairing"});
    // Added again while it is stopped, it is there once.
    w.on<t::Hit>("pairing", [&](World&, Id, const t::Hit&) { b.order.push_back("newer observer"); });
    CHECK(step() == Names{"system"});
    CHECK((w.library() == std::vector<World::LibraryInfo>{{"pairing", Phase::Systems, false, true}, {"pairing", Phase::Observers, true, false}}));
    w.stop_system("pairing");
    CHECK(w.system("pairing"));
    CHECK(step() == Names{"system", "newer observer"});
    CHECK_FALSE(w.system("pairing"));
}
