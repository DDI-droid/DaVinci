// Agent code's world: deferred structural changes and events, compiled layouts, payloads.
#include <doctest/doctest.h>

#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/payloads.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

namespace m9 {
struct Spin {
    float rate;
};
struct Plain {
    float a;
    int32_t b;
};
} // namespace m9

DV_FIELDS(m9::Spin, rate)

namespace {

constexpr uint16_t kPad = 2;

// The board process's world and agent code's deferred world over the same store, as in shared memory.
struct Pair {
    std::unique_ptr<World> home = test_world(kNodeDevice);
    World agent{&home->store()};
    Pair() { register_framework(*home); }
};

// Applies a deferred world's changes as the process that owns the store does, placeholders mapped to the board's types.
void apply_turn(World& w, const std::vector<StructChange>& changes) {
    std::unordered_map<TypeId, TypeId> bound;
    auto type = [&](TypeId t) {
        auto it = bound.find(t);
        return it == bound.end() ? t : it->second;
    };
    for (const StructChange& c : changes) {
        switch (c.kind) {
        case StructChange::Kind::Create: w.create_with_id(c.id, c.parent); break;
        case StructChange::Kind::Destroy: w.destroy(c.id); break;
        case StructChange::Kind::Set: c.has_value ? w.set_raw(c.id, type(c.type), c.value.data()) : w.add_raw(c.id, type(c.type), c.value.data()); break;
        case StructChange::Kind::Remove: w.remove_raw(c.id, type(c.type)); break;
        case StructChange::Kind::Parent: w.set_parent(c.id, c.parent); break;
        case StructChange::Kind::Copy: w.copy_as(c.source, c.parent, c.id); break;
        case StructChange::Kind::Twin: w.copy_as(c.source, w.parent(c.source), c.id); break;
        case StructChange::Kind::Register: bound[c.type] = w.component(c.desc); break;
        case StructChange::Kind::Event: w.send_raw(c.id, type(c.type), c.value.data(), c.value.size()); break;
        case StructChange::Kind::ToFront: order::to_front(w, c.id); break;
        case StructChange::Kind::PlaceAbove: order::place_above(w, c.id, c.source); break;
        case StructChange::Kind::Ask: break;
        }
    }
}

std::vector<StructChange::Kind> kinds(const std::vector<StructChange>& changes) {
    std::vector<StructChange::Kind> out;
    for (const StructChange& c : changes) out.push_back(c.kind);
    return out;
}

const TypeDesc* plain_layout(std::string_view cxx_name) {
    static const TypeDesc d = [] {
        TypeDesc desc;
        desc.name = "Plain";
        desc.size = sizeof(m9::Plain);
        desc.align = alignof(m9::Plain);
        desc.fields = {{"a", 0, 4, 1, Scalar::F32}, {"b", 4, 4, 1, Scalar::I32}};
        return desc;
    }();
    return cxx_name == "m9::Plain" ? &d : nullptr;
}

} // namespace

TEST_CASE("deferred: values an element carries are written in place; structural changes queue in program order with ids reserved at once") {
    Pair p;
    World& home = *p.home;
    Id a = home.create();
    home.set(a, t::Pos{1, 2});
    Id b = home.create();
    home.type<t::Frozen>();
    p.agent.set_deferred(true);
    CHECK(p.agent.set(a, t::Pos{3, 4}));
    CHECK(home.get<t::Pos>(a)->x == 3);
    Id kid = p.agent.create(a);
    REQUIRE(kid);
    CHECK(!home.alive(kid));
    CHECK(p.agent.set(kid, t::Pos{5, 6}));
    CHECK(p.agent.add<t::Frozen>(a));
    CHECK(!home.has<t::Frozen>(a));
    CHECK(p.agent.set_parent(b, a));
    CHECK(home.parent(b) == Id{});
    Id twin = p.agent.copy(a, Id{});
    REQUIRE(twin);
    CHECK(p.agent.destroy(b));
    CHECK(p.agent.set(b, t::Pos{7, 8}));
    CHECK(p.agent.remove<t::Pos>(a));
    p.agent.flush();
    CHECK(home.alive(b));
    CHECK(home.has<t::Pos>(a));
    CHECK(kid.counter() < twin.counter());
    CHECK(home.store().next_counter(kNodeDevice) > twin.counter());

    std::vector<StructChange> q = p.agent.take_structure();
    CHECK(p.agent.take_structure().empty());
    using K = StructChange::Kind;
    CHECK(kinds(q) == std::vector<K>{K::Create, K::Set, K::Set, K::Parent, K::Copy, K::Destroy, K::Set, K::Remove});
    apply_turn(home, q);
    CHECK(home.parent(kid) == a);
    CHECK(home.get<t::Pos>(kid)->y == 6);
    CHECK(home.has<t::Frozen>(a));
    CHECK(!home.has<t::Pos>(a));
    CHECK(!home.alive(b));
    REQUIRE(home.alive(twin));
    CHECK(home.has<t::Frozen>(twin));
    CHECK(home.get<t::Pos>(twin)->x == 3);
    CHECK(home.kids(twin).size() == 2);
}

TEST_CASE("deferred: a type new to the board queues its layout once, and writes of it use a placeholder until the world rebinds") {
    Pair p;
    Id e = p.home->create();
    p.agent.set_deferred(true);
    TypeId held = p.agent.type<m9::Spin>();
    CHECK(unbound(held));
    CHECK(p.agent.component(describe<m9::Spin>()) == held);
    CHECK(p.home->store().find_type(Reflect<m9::Spin>::name) == kNoType);
    CHECK(p.agent.set(e, m9::Spin{2}));
    CHECK(p.agent.set(e, m9::Spin{3}));

    std::vector<StructChange> q = p.agent.take_structure();
    using K = StructChange::Kind;
    REQUIRE(kinds(q) == std::vector<K>{K::Register, K::Set, K::Set});
    CHECK(q[0].type == held);
    CHECK(q[0].desc.name == Reflect<m9::Spin>::name);
    CHECK(q[2].type == held);
    apply_turn(*p.home, q);
    CHECK(p.home->get<m9::Spin>(e)->rate == 3);
    p.agent.rebind_types();
    CHECK(!unbound(p.agent.type<m9::Spin>()));
    CHECK(p.agent.get<m9::Spin>(e)->rate == 3);
    CHECK(p.agent.set(e, m9::Spin{4}));
    CHECK(p.agent.take_structure().empty());
    CHECK(p.home->get<m9::Spin>(e)->rate == 4);
}

TEST_CASE("deferred: events, even to elements this world made, queue with the structural changes for the process that owns the store to emit") {
    Pair p;
    Id mine = p.home->create();
    int heard = 0, home_heard = 0;
    p.agent.on<t::Hit>([&](World&, Id, const t::Hit&) { ++heard; });
    p.home->on<t::Hit>([&](World&, Id, const t::Hit&) { ++home_heard; });
    p.agent.set_deferred(true);
    CHECK(p.agent.send(mine, t::Hit{3}));
    Id fresh = p.agent.create();
    CHECK(p.agent.send(fresh, t::Hit{5}));
    p.agent.dispatch();
    CHECK(heard == 0);
    std::vector<StructChange> changes = p.agent.take_structure();
    using K = StructChange::Kind;
    REQUIRE(kinds(changes) == std::vector<K>{K::Event, K::Create, K::Event});
    CHECK(changes[0].id == mine);
    CHECK(changes[0].type == p.home->type<t::Hit>());
    t::Hit got{};
    REQUIRE(changes[0].value.size() == sizeof(got));
    std::memcpy(&got, changes[0].value.data(), sizeof(got));
    CHECK(got.force == 3);
    CHECK(changes[2].id == fresh);
    apply_turn(*p.home, changes);
    p.home->step();
    CHECK(home_heard == 2);

    p.agent.set_deferred(false);
    CHECK(p.agent.send(mine, t::Hit{4}));
    p.agent.dispatch();
    CHECK(heard == 1);
    CHECK(p.agent.take_structure().empty());
}

TEST_CASE("deferred: a component that a turn removes and then sets or adds is there after the turn, with its new value") {
    Pair p;
    World& home = *p.home;
    const Id set = home.create(), added = home.create(), removed = home.create(), other = home.create();
    for (const Id id : {set, added, removed, other}) home.set(id, t::Pos{1, 2});
    p.agent.set_deferred(true);
    p.agent.remove<t::Pos>(set);
    p.agent.set(set, t::Pos{3, 4});
    p.agent.set(set, t::Pos{5, 6});
    p.agent.remove<t::Pos>(added);
    p.agent.add<t::Pos>(added);
    p.agent.remove<t::Pos>(removed);
    p.agent.set(removed, t::Pos{3, 4});
    p.agent.remove<t::Pos>(removed);
    // One that stays is still written at once.
    p.agent.set(other, t::Pos{7, 8});
    CHECK(home.get<t::Pos>(other)->x == 7);
    apply_turn(home, p.agent.take_structure());
    REQUIRE(home.has<t::Pos>(set));
    CHECK(home.get<t::Pos>(set)->x == 5);
    REQUIRE(home.has<t::Pos>(added));
    CHECK(home.get<t::Pos>(added)->x == 0);
    CHECK_FALSE(home.has<t::Pos>(removed));

    p.agent.set(set, t::Pos{9, 9});
    CHECK(home.get<t::Pos>(set)->x == 9);
    CHECK(p.agent.take_structure().empty());
}

TEST_CASE("deferred: a turn asks for an asynchronous system like for any other") {
    Pair p;
    std::vector<std::string> told;
    p.agent.on_error = [&](const std::string& why) { told.push_back(why); };
    p.agent.set_deferred(true);
    p.agent.system("train", [](World&) {}, asynchronous);
    CHECK(told.empty());
    const std::vector<World::SystemAsk> asks = p.agent.take_asks();
    REQUIRE(asks.size() == 1);
    CHECK(asks[0].kind == World::SystemAsk::Kind::Add);
    CHECK(asks[0].name == "train");
    CHECK(asks[0].asynchronous);
}

TEST_CASE("create_with_id, copy and copy_as refuse a taken id; a copy takes the source's children") {
    auto w = test_world(kPad);
    register_framework(*w);
    Id open = w->create();
    Id src = w->create(open);
    w->set(src, t::Pos{1, 2});
    Id src_kid = w->create(src);
    w->set(src_kid, t::Pos{3, 4});

    Id made(kPad, 1000);
    CHECK(w->create_with_id(made, open));
    CHECK(w->parent(made) == open);
    CHECK(!w->create_with_id(made, open));

    Id twin(kPad, 2000);
    CHECK(w->copy_as(src, open, twin) == twin);
    CHECK(w->parent(twin) == open);
    CHECK(w->get<t::Pos>(twin)->y == 2);
    REQUIRE(w->kids(twin).size() == 1);
    Id twin_kid = *w->kids(twin).begin();
    CHECK(twin_kid != src_kid);
    CHECK(w->get<t::Pos>(twin_kid)->x == 3);
    CHECK(w->copy_as(src, open, twin) == Id{});
    CHECK(w->copy_as(src, open, made) == Id{});
    CHECK(!w->has<t::Pos>(made));
}

TEST_CASE("compiled layouts: a component without DV_FIELDS takes the layout this process's compiler reported for its C++ name") {
    CHECK(detail::cxx_name<m9::Plain>() == "m9::Plain");
    CHECK(detail::cxx_name<t::Pos>() == "t::Pos");
    set_compiled_layouts(&plain_layout);
    TypeDesc d = describe<m9::Plain>();
    CHECK(d.name == "Plain");
    REQUIRE(d.fields.size() == 2);
    CHECK(d.fields[1].kind == Scalar::I32);
    auto w = test_world(kNodeDevice);
    Id e = w->create();
    CHECK(w->set(e, m9::Plain{1.5f, 7}));
    TypeId plain = w->store().find_type("Plain");
    REQUIRE(plain != kNoType);
    CHECK(w->type<m9::Plain>() == plain);
    CHECK(w->get<m9::Plain>(e)->b == 7);
    set_compiled_layouts(nullptr);
}

TEST_CASE("payloads: on_put hears each payload new here once; loads through fetch are not puts") {
    Payloads p;
    std::vector<Hash128> heard;
    p.on_put = [&](Hash128 h, const void*, size_t) { heard.push_back(h); };
    Hash128 a = p.put("abc", 3);
    p.put("abc", 3);
    CHECK(heard == std::vector<Hash128>{a});
    const std::string stored = "xyz";
    Hash128 b = content_hash(stored.data(), stored.size());
    p.backing = [&](Hash128 h, std::vector<std::byte>& out) {
        if (h != b) return false;
        const auto* bytes = reinterpret_cast<const std::byte*>(stored.data());
        out.assign(bytes, bytes + stored.size());
        return true;
    };
    REQUIRE(p.fetch(b));
    CHECK(heard.size() == 1);
}
