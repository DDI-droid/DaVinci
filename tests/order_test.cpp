#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
#include <set>

#include "davinci/lib/board.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/render/renderer.hpp"
#include "test_world.hpp"

using namespace dv;
using order::Key;

namespace {

struct Board {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Board() { lib.open(); }
    Id place(int32_t layer = 0) {
        Id id = w->create(lib.root());
        Placement p;
        p.layer = layer;
        w->set(id, p);
        return id;
    }
    Key key(Id id) { return order::key_of(*w->get<Placement>(id)); }
    void set_key(Id id, Key k) {
        Placement p = *w->get<Placement>(id);
        order::set_key(p, k);
        w->set(id, p);
        lib.order().update(*w, id);
    }
    // The layer's elements, bottom first.
    std::vector<Id> stack(int32_t layer = 0) {
        std::vector<Id> out;
        if (const auto* s = lib.order().layer(layer))
            for (const order::Entry& e : *s) out.push_back(e.id);
        return out;
    }
};

} // namespace

TEST_CASE("order: a key's bytes compare as its number, most significant first") {
    Placement a, b;
    order::set_key(a, Key(1) << 64);
    order::set_key(b, (Key(1) << 64) + 1);
    CHECK(order::key_of(a) == Key(1) << 64);
    CHECK(std::memcmp(a.order, b.order, sizeof(a.order)) < 0);
    order::set_key(a, order::kMaxKey);
    CHECK(std::memcmp(a.order, b.order, sizeof(a.order)) > 0);
    CHECK(order::key_of(a) == order::kMaxKey);
}

TEST_CASE("order: new elements take keys above their layer's last, in the order they were made") {
    Board b;
    Id first = b.place(), second = b.place(), other = b.place(5), third = b.place();
    b.w->step();
    CHECK(b.key(first) > 0);
    CHECK(b.key(first) < b.key(second));
    CHECK(b.key(second) < b.key(third));
    CHECK(b.key(other) > 0);
    CHECK(b.stack() == std::vector<Id>{first, second, third});
    CHECK(b.stack(5) == std::vector<Id>{other});
    Id later = b.place();
    b.w->step();
    CHECK(b.key(later) > b.key(third));
}

TEST_CASE("order: moving an element writes only its own key") {
    Board b;
    Id x = b.place(), y = b.place(), z = b.place();
    b.w->step();
    Key ky = b.key(y), kz = b.key(z);
    REQUIRE(order::to_front(*b.w, b.lib.order(), x));
    CHECK(b.stack() == std::vector<Id>{y, z, x});
    CHECK(b.key(y) == ky);
    CHECK(b.key(z) == kz);
    REQUIRE(order::to_back(*b.w, b.lib.order(), z));
    CHECK(b.stack() == std::vector<Id>{z, y, x});
    REQUIRE(order::place_above(*b.w, b.lib.order(), x, z));
    CHECK(b.stack() == std::vector<Id>{z, x, y});
    CHECK(b.key(y) == ky);
}

TEST_CASE("order: two devices making elements at once take different keys") {
    order::Index index;
    std::set<Key> keys;
    for (uint16_t device = 1; device <= 8; ++device) keys.insert(order::after_last(index, 0, Id(device, 1)));
    CHECK(keys.size() == 8);
}

TEST_CASE("order: with no room between neighbours, the keys of neighbours this device may change are spread out") {
    Board b;
    Id low = b.place(), high = b.place(), top = b.place(), moved = b.place();
    b.w->step();
    b.set_key(low, 100);
    b.set_key(high, 101);
    b.set_key(top, Key(1) << 80);
    REQUIRE(order::place_above(*b.w, b.lib.order(), moved, low));
    CHECK(b.stack() == std::vector<Id>{low, moved, high, top});
    std::set<Key> distinct;
    for (Id id : b.stack()) distinct.insert(b.key(id));
    CHECK(distinct.size() == 4);
}

TEST_CASE("order: a rebalance never writes a key this device may not change") {
    Board b;
    Id low = b.place(), high = b.place(), above = b.place(), moved = b.place();
    b.w->step();
    b.set_key(low, 100);
    b.set_key(high, 101);
    b.set_key(above, 102);
    std::set<uint64_t> locked{low.v, high.v, above.v};
    auto may_change = [&](World&, Id id) { return !locked.count(id.v); };

    SUBCASE("both neighbours locked: the element goes to the nearest gap that can be made") {
        REQUIRE(order::place_above(*b.w, b.lib.order(), moved, low, may_change));
        CHECK(b.key(low) == 100);
        CHECK(b.key(high) == 101);
        CHECK(b.key(above) == 102);
        CHECK(b.stack() == std::vector<Id>{low, high, above, moved});
    }
    SUBCASE("one neighbour may change: only it moves, within the locked bounds") {
        locked.erase(high.v);
        b.set_key(above, 104);
        REQUIRE(order::place_above(*b.w, b.lib.order(), moved, low, may_change));
        CHECK(b.key(low) == 100);
        CHECK(b.key(above) == 104);
        CHECK(b.stack() == std::vector<Id>{low, moved, high, above});
    }
    SUBCASE("an element this device may not change is not moved at all") {
        CHECK_FALSE(order::to_front(*b.w, b.lib.order(), low, may_change));
        CHECK(b.key(low) == 100);
    }
}

TEST_CASE("order: elements from before order keys keep their made order, and can be moved under them") {
    Board b;
    Id old1 = b.place(), old2 = b.place(), moved = b.place();
    b.w->step();
    b.set_key(old1, 0);
    b.set_key(old2, 0);
    CHECK(b.stack() == std::vector<Id>{old1, old2, moved});
    REQUIRE(order::to_back(*b.w, b.lib.order(), moved));
    CHECK(b.stack() == std::vector<Id>{moved, old1, old2});
}

TEST_CASE("order: draw order and hit order follow the key: an element moved to the back is drawn first and hit last") {
    Board b;
    Id under = b.place(), over = b.place();
    b.w->step();
    auto at = [&](Id id) { return *b.w->get<WorldPlacement>(id); };
    CHECK(render::drawn_before(render::draw_key(at(under), under), render::draw_key(at(over), over)));
    CHECK(input::in_front(at(over), over, at(under), under));
    REQUIRE(order::to_back(*b.w, b.lib.order(), over));
    b.w->step();
    CHECK(order::key_of(*b.w->get<Placement>(over)) < order::key_of(*b.w->get<Placement>(under)));
    CHECK(render::drawn_before(render::draw_key(at(over), over), render::draw_key(at(under), under)));
    CHECK(input::in_front(at(under), under, at(over), over));
}
