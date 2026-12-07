#include <doctest/doctest.h>

#include <map>
#include <random>
#include <set>

#include "test_components.hpp"

using namespace dv;

TEST_CASE("ids: device and counter, never reused") {
    auto w = World::create(3, size_t(1) << 30);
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

TEST_CASE("reflection: fields, nested vectors, arrays and ids") {
    auto w = World::create(0, size_t(1) << 30);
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

TEST_CASE("components: values survive moves between tables") {
    auto w = World::create(0, size_t(1) << 30);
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

TEST_CASE("components: more types than the first stride") {
    auto w = World::create(0, size_t(1) << 30);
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

TEST_CASE("changes: each changed component is reported once, with moves and deletes") {
    auto w = World::create(0, size_t(1) << 30);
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

TEST_CASE("hierarchy: links, cycles, orphaning and whole-tree deletes") {
    auto w = World::create(0, size_t(1) << 30);
    Id root = w->create();
    Id a = w->create(root), b = w->create(root), a1 = w->create(a);
    CHECK(w->parent(a1) == a);
    CHECK(!w->set_parent(root, a1));
    std::vector<Id> kids;
    w->children(root, [&](Id c) { kids.push_back(c); });
    CHECK(kids.size() == 2);
    w->store().destroy(a);
    CHECK(w->alive(a1));
    CHECK(!w->parent(a1));
    w->set_parent(a1, b);
    w->destroy(root);
    CHECK(!w->alive(b));
    CHECK(!w->alive(a1));
}

TEST_CASE("copy: a subtree with fresh ids and remapped internal references") {
    auto w = World::create(0, size_t(1) << 30);
    Id outside = w->create();
    Id root = w->create();
    Id x = w->create(root), y = w->create(root);
    w->set(root, t::Pos{5, 6});
    w->set(x, t::Link{y, {outside, root}});
    w->set(y, t::Selected{7});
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
}

TEST_CASE("pages: records of deleted elements are freed") {
    auto w = World::create(0, size_t(1) << 30);
    Store& s = w->store();
    std::vector<Id> ids;
    for (int i = 0; i < 20000; ++i) ids.push_back(w->create());
    s.drain_log([](const StructOp&) {});
    size_t used = s.arena->used();
    for (Id e : ids) w->destroy(e);
    s.drain_log([](const StructOp&) {});
    CHECK(s.arena->used() < used);
    CHECK(!s.loc(ids[10]));
    CHECK(!w->alive(ids.back()));
}

TEST_CASE("model check: random operations agree with a reference model") {
    auto w = World::create(0, size_t(2) << 30);
    Store& s = w->store();
    std::mt19937_64 rng(42);
    struct Ref {
        std::map<TypeId, std::vector<uint8_t>> comps;
        Id parent;
    };
    std::map<uint64_t, Ref> ref;
    std::vector<Id> ids;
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
            REQUIRE(s.live == ref.size());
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
