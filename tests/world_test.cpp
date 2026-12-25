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

INDEX_CASE("query: results carry handles that find their element without the id table") {
    auto w = make_world(0, size_t(1) << 30, ix);
    std::vector<Id> ids;
    for (int i = 0; i < 300; ++i) {
        ids.push_back(w->create());
        w->set(ids.back(), t::Pos{float(i), 0});
        if (i % 3 == 0) w->set(ids.back(), t::Selected{uint32_t(i)});
    }
    std::vector<Handle> seen;
    w->query<const t::Pos>().each([&](Handle h, const t::Pos& p) {
        CHECK(w->store().id_at(h.slot) == h.id);
        CHECK(w->get<t::Pos>(h) == &p);
        seen.push_back(h);
    });
    REQUIRE(seen.size() == ids.size());
    size_t sparse = 0;
    w->query<const t::Selected>().each([&](Handle h, const t::Selected& s) {
        CHECK(w->get<t::Selected>(h) == &s);
        ++sparse;
    });
    CHECK(sparse == 100);
    // The first run of slots empties, then serves other ids.
    for (Handle h : seen)
        if (run_of(h) == run_of(seen[0])) w->destroy(h.id);
    CHECK(!w->alive(seen[0]));
    Handle fresh;
    while (run_of(fresh) != run_of(seen[0])) {
        fresh = w->handle(w->create());
        w->set(fresh, t::Pos{-1, 0});
    }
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
        CHECK(w->store().slot_of(h) == h.slot);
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
