// Regressions for the M1 code review findings.
#include <doctest/doctest.h>

#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

TEST_CASE("review: new sparse types registered inside a query do not move the pools it holds") {
    auto w = test_world(0, size_t(1) << 30);
    for (int i = 0; i < 64; ++i) {
        Id e = w->create();
        w->set(e, t::Pos{float(i), 0});
        w->set(e, t::Selected{uint32_t(i)});
    }
    int seen = 0;
    w->query<t::Pos, t::Selected>().each_tracked([&](Id e, Mut<t::Pos> p, Mut<t::Selected> s) {
        if (seen == 3) {
            TypeId extra[16];
            for (int k = 0; k < 16; ++k) {
                TypeDesc d;
                d.name = "late" + std::to_string(k);
                d.size = 4;
                d.align = 4;
                d.storage = Storage::Sparse;
                extra[k] = w->component(d);
            }
            uint32_t v = 7;
            w->set_raw(e, extra[15], &v);
        }
        p->y = 1;
        s->by += 100;
        ++seen;
    });
    CHECK(seen == 64);
    size_t ok = 0;
    w->query<const t::Selected>().each([&](Id, const t::Selected& s) { ok += s.by >= 100; });
    CHECK(ok == 64);
    CHECK(w->store().arena->check());
}

TEST_CASE("review: writes inside a query land in program order") {
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    w->set(e, t::Pos{1, 1});
    w->set(e, t::Vel{5, 5});
    Id copied;
    w->query<const t::Pos>().each([&](Id id, const t::Pos&) {
        w->remove<t::Vel>(id);
        w->set(id, t::Vel{1, 0});
        copied = w->copy(id, Id{});
        w->set(id, t::Pos{9, 9});
    });
    REQUIRE(w->has<t::Vel>(e));
    CHECK(w->get<t::Vel>(e)->x == 1);
    CHECK(w->get<t::Pos>(copied)->x == 1);
    CHECK(w->get<t::Pos>(e)->x == 9);
}

TEST_CASE("review: a query filtered by a sparse component marks only the rows it visited") {
    auto w = test_world(0, size_t(1) << 30);
    Store& s = w->store();
    for (int i = 0; i < 100; ++i) {
        Id e = w->create();
        w->set(e, t::Pos{float(i), 0});
        if (i < 10) w->set(e, t::Selected{1});
    }
    s.drain_changes([](Id, TypeId, const void*) {});
    w->query<t::Pos, const t::Selected>().each([](Id, t::Pos& p, const t::Selected&) { p.y = 1; });
    size_t marked = 0;
    s.drain_changes([&](Id, TypeId ty, const void*) { marked += ty == w->type<t::Pos>(); });
    CHECK(marked == 10);
}

TEST_CASE("review: authors return to the world's author after systems and observers") {
    auto w = test_world(0, size_t(1) << 30);
    w->set_author(Author{3, 0});
    Id e = w->create();
    w->set(e, t::Pos{0, 0});
    w->system("agent", [&](World& wd) { wd.set(e, t::Vel{1, 1}); }, Author{0, 7});
    w->on_set<t::Vel>([](World&, Id, const t::Vel&) {}, Author{0, 9});
    w->step();
    std::vector<Change> last;
    w->system(World::Phase::Publish, "last", [&](World& wd) {
        const auto ch = wd.step_changes();
        last.assign(ch.begin(), ch.end());
    });
    w->set(e, t::Pos{2, 2});
    w->step();
    bool pos_by_user = false;
    for (auto& c : last) pos_by_user |= c.type == w->type<t::Pos>() && c.author.device == 3 && c.author.agent == 0;
    CHECK(pos_by_user);
}

TEST_CASE("review: dispatch outside a step does not replay what it already handled") {
    auto w = test_world(0, size_t(1) << 30);
    int fired = 0;
    w->on_set<t::Pos>([&](World&, Id, const t::Pos&) { ++fired; });
    Id e = w->create();
    w->set(e, t::Pos{1, 1});
    w->collect(w->author());
    w->dispatch();
    w->dispatch();
    w->step();
    CHECK(fired == 1);
}

TEST_CASE("review: deleting an element tells on_remove about each of its components") {
    auto w = test_world(0, size_t(1) << 30);
    int pos_removed = 0, sel_removed = 0;
    w->on_remove<t::Pos>([&](World&, Id, const t::Pos&) { ++pos_removed; });
    w->on_remove<t::Selected>([&](World&, Id, const t::Selected&) { ++sel_removed; });
    Id e = w->create();
    w->set(e, t::Pos{1, 1});
    w->set(e, t::Selected{2});
    w->step();
    w->destroy(e);
    w->step();
    CHECK(pos_removed == 1);
    CHECK(sel_removed == 1);
}

TEST_CASE("review: small worlds, self parents, re-registering a type the same way") {
    auto w = test_world(0, size_t(16) << 20);
    Store& s = w->store();
    Id id(0, 500);
    CHECK(s.create_with_id(id, id));
    CHECK(!s.parent(id));
    TypeId hit = w->type<t::Hit>();
    CHECK(s.register_type(describe<t::Hit>()) == hit);
}

TEST_CASE("review: queries bind tag components to real memory") {
    auto w = test_world(0, size_t(1) << 30);
    Id e = w->create();
    w->set(e, t::Pos{1, 1});
    w->add<t::Frozen>(e);
    int n = 0;
    w->query<const t::Pos, const t::Frozen>().each([&](Id, const t::Pos&, const t::Frozen&) { ++n; });
    CHECK(n == 1);
}
