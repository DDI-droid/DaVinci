#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <unordered_map>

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
    Id place(int32_t layer = 0, Id parent = {}) {
        Id id = w->create(parent ? parent : lib.root());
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
    // A parent's children, bottom first; the board's top level by default.
    std::vector<Id> stack(Id parent = {}) {
        std::vector<Id> out;
        if (const auto* s = lib.order().children(parent ? parent : lib.root()))
            for (const order::Entry& e : *s) out.push_back(e.id);
        return out;
    }
    WorldPlacement at(Id id) { return *w->get<WorldPlacement>(id); }
    bool drawn_before(Id a, Id b) { return render::drawn_before(render::draw_key(at(a), a, lib.order()), render::draw_key(at(b), b, lib.order())); }
    bool in_front(Id a, Id b) { return input::in_front(at(a), a, at(b), b, lib.order()); }
};

// All that has a place in the tree, from the world alone: a parent before its children, siblings by key and then id, and what has no parent with a place by that parent's id.
std::vector<Id> whole_tree(World& w) {
    std::map<uint64_t, std::vector<order::Entry>> children;
    std::set<uint64_t> placed;
    w.query<const Placement>().each([&](Id id, const Placement& p) {
        if (w.has<Root>(id)) return;
        placed.insert(id.v);
        children[w.parent(id).v].push_back({order::key_of(p), id});
    });
    std::vector<Id> out;
    const std::function<void(uint64_t)> walk = [&](uint64_t parent) {
        const auto here = children.find(parent);
        if (here == children.end()) return;
        std::sort(here->second.begin(), here->second.end());
        for (const order::Entry& e : here->second) {
            out.push_back(e.id);
            walk(e.id.v);
        }
    };
    for (const auto& [parent, entries] : children)
        if (!placed.contains(parent)) walk(parent);
    return out;
}

// The same entities as their ranks put them.
std::vector<Id> by_rank(World& w, const order::Index& index) {
    std::vector<Id> out = whole_tree(w);
    std::sort(out.begin(), out.end(), [&](Id a, Id b) { return a < b; });
    std::sort(out.begin(), out.end(), [&](Id a, Id b) { return index.rank(a) < index.rank(b); });
    return out;
}

// Whether each entity's rank is above that of the one before it in a walk through the whole tree.
bool ranks_rise(World& w, const order::Index& index) {
    const std::vector<Id> all = whole_tree(w);
    return std::adjacent_find(all.begin(), all.end(), [&](Id a, Id b) { return index.rank(a) >= index.rank(b); }) == all.end();
}

// Counts Placement writes, to see how many keys a move rewrites.
struct Writes {
    World& w;
    size_t placements = 0;
    explicit Writes(World& world) : w(world) {
        w.system(World::Phase::Publish, "test.writes", [this](World& world) {
            for (const Change& c : world.step_changes())
                if (c.type == world.type<Placement>()) ++placements;
        });
    }
    ~Writes() { w.remove_system("test.writes"); }
};

bool same(const WorldPlacement& a, const WorldPlacement& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

} // namespace

TEST_CASE("board: world_placement_now gives in a step the WorldPlacement an entity has after it, through all its parents, and leaves the last one as it was") {
    Board b;
    World& w = *b.w;
    const Id shelf = b.place(), card = b.place(3, shelf), group = w.create(shelf), in_group = b.place(0, group), moved = b.place();
    w.set(card, Bounds{{0, 0, 0}, {2, 1, 0}});
    w.step();
    const std::vector<Id> all{b.lib.root(), shelf, card, in_group, moved};
    std::vector<WorldPlacement> before, now, last;
    for (Id id : all) before.push_back(b.at(id));
    w.system("test.move", [&](World&) {
        const Mut<Placement> at = w.write<Placement>(shelf);
        at->pos = {10, 20, 0};
        at->rot = {0, 0, std::sqrt(0.5f), std::sqrt(0.5f)};
        at->scale = {2, 2, 2};
        w.write<Placement>(card)->pos = {5, 0, 0};
        w.set_parent(moved, card);
        for (Id id : all) {
            now.push_back(board::world_placement_now(w, id).value());
            last.push_back(b.at(id));
        }
    });
    w.step();
    for (size_t i = 0; i < all.size(); ++i) {
        CAPTURE(i);
        CHECK(same(now[i], b.at(all[i])));
        CHECK(same(last[i], before[i]));
    }
    CHECK(now[2].pos.y == doctest::Approx(30));
    CHECK(now[2].bmax.y == doctest::Approx(34));
}

TEST_CASE("board: world_placement_now gives nothing for an entity without a Placement and for one that was deleted in this step") {
    Board b;
    World& w = *b.w;
    const Id card = b.place(), deleted = b.place();
    w.step();
    w.remove<Placement>(card);
    w.destroy(deleted);
    CHECK_FALSE(board::world_placement_now(w, card));
    CHECK_FALSE(board::world_placement_now(w, deleted));
}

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

TEST_CASE("order: new elements take keys above their last sibling, starting mid-way, in the order they were made") {
    Board b;
    Id first = b.place(), second = b.place(), other = b.place(5), third = b.place();
    b.w->step();
    CHECK(b.key(first) >= order::kMiddle);
    CHECK(b.key(first) < b.key(second));
    CHECK(b.key(second) < b.key(other));
    CHECK(b.key(other) < b.key(third));
    CHECK(b.stack() == std::vector<Id>{first, second, other, third});
    Id child = b.place(0, first);
    b.w->step();
    CHECK(b.key(child) >= order::kMiddle);
    CHECK(b.stack(first) == std::vector<Id>{child});
    Id later = b.place();
    b.w->step();
    CHECK(b.key(later) > b.key(third));
}

TEST_CASE("order: an element made by a system after the library's takes its key in the same step, before it is published") {
    Board b;
    Id made;
    b.w->system("test.make", [&](World& w) {
        if (made) return;
        made = w.create(b.lib.root());
        w.set(made, Placement{});
    });
    Key published = 0;
    b.w->system(World::Phase::Publish, "test.published", [&](World& w) {
        if (made && !published) published = order::key_of(*w.get<Placement>(made));
    });
    b.w->step();
    CHECK(published != 0);
    b.w->remove_system("test.published");
}

TEST_CASE("order: moving an element writes only its own key, to the back as to the front, however often") {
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
    b.w->step();
    Writes writes(*b.w);
    constexpr int kMoves = 200;
    for (int i = 0; i < kMoves; ++i) {
        REQUIRE(order::to_back(*b.w, b.lib.order(), i % 2 ? x : y));
        b.w->step();
    }
    CHECK(writes.placements == size_t(kMoves));
}

TEST_CASE("order: two devices making elements at once take different keys") {
    order::Index index;
    std::set<Key> keys;
    for (uint16_t device = 1; device <= 8; ++device) keys.insert(order::after_last(index, Id{}, Id(device, 1)));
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

    SUBCASE("both neighbours locked: the element goes to the nearest place that can be made, above first") {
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

TEST_CASE("order: to the back past a locked sibling with no room under it goes just above that sibling, not to the top") {
    Board b;
    Id locked_first = b.place(), a = b.place(), c = b.place(), moved = b.place();
    b.w->step();
    b.set_key(locked_first, 0);
    b.set_key(a, 0);
    b.set_key(c, 0);
    auto may_change = [&](World&, Id id) { return id != locked_first; };
    REQUIRE(order::to_back(*b.w, b.lib.order(), moved, may_change));
    CHECK(b.stack() == std::vector<Id>{locked_first, moved, a, c});
    CHECK(b.key(locked_first) == 0);
}

TEST_CASE("order: elements from before order keys get keys once, in their made order, and then a move writes one key") {
    Board b;
    constexpr int kOld = 300;
    std::vector<Id> old;
    for (int i = 0; i < kOld; ++i) old.push_back(b.place());
    Id moved = b.place();
    b.w->step();
    for (Id id : old) b.set_key(id, 0);
    b.w->step();
    b.lib.update_all();
    b.w->step();
    std::vector<Id> want = old;
    want.push_back(moved);
    CHECK(b.stack() == want);
    for (Id id : old) CHECK(b.key(id) != 0);
    Writes writes(*b.w);
    REQUIRE(order::to_back(*b.w, b.lib.order(), moved));
    b.w->step();
    CHECK(writes.placements == 1);
    CHECK(b.stack().front() == moved);
}

TEST_CASE("order: draw order is the layer, then tree order: a parent before its children, siblings by key") {
    Board b;
    Id a = b.place(), c = b.place();
    Id group = b.place();
    b.w->step();
    REQUIRE(b.w->set_parent(a, group));
    REQUIRE(b.w->set_parent(c, group));
    b.w->step();
    CHECK(b.stack(group) == std::vector<Id>{a, c});
    CHECK(b.drawn_before(group, a));
    CHECK(b.drawn_before(group, c));
    CHECK(b.drawn_before(a, c));
    CHECK(b.in_front(a, group));
    CHECK(b.in_front(c, a));
    Id later = b.place();
    Id raised = b.place(1);
    b.w->step();
    CHECK(b.drawn_before(c, later));
    CHECK(b.drawn_before(later, raised));
    CHECK(b.drawn_before(a, raised));
}

TEST_CASE("order: draw order and hit order follow the key: an element moved to the back is drawn first and hit last") {
    Board b;
    Id under = b.place(), over = b.place();
    b.w->step();
    CHECK(b.drawn_before(under, over));
    CHECK(b.in_front(over, under));
    REQUIRE(order::to_back(*b.w, b.lib.order(), over));
    b.w->step();
    CHECK(order::key_of(*b.w->get<Placement>(over)) < order::key_of(*b.w->get<Placement>(under)));
    CHECK(b.drawn_before(over, under));
    CHECK(b.in_front(under, over));
}

TEST_CASE("order: without the index an entity moves among its siblings just as with it, new ones too, and children gives them in order") {
    Board b;
    World& w = *b.w;
    Id x = b.place(), y = b.place(), z = b.place();
    w.step();
    const auto read = [&] {
        std::vector<Id> out;
        order::children(w, b.lib.root(), [&](Id id) { out.push_back(id); });
        return out;
    };
    const auto moved = [&](const std::vector<Id>& expected) {
        CHECK(read() == expected);
        w.step();
        CHECK(b.stack() == expected);
    };
    Writes writes(w);
    CHECK(order::to_front(w, x));
    moved({y, z, x});
    CHECK(order::to_back(w, z));
    moved({z, y, x});
    CHECK(order::place_above(w, x, z));
    moved({z, x, y});
    CHECK(writes.placements == 3);

    const Id made = b.place(), later = b.place();
    CHECK(order::place_above(w, made, later));
    moved({z, x, y, later, made});
    CHECK_FALSE(order::place_above(w, made, b.place(0, x)));
    CHECK_FALSE(order::to_front(w, w.create(b.lib.root())));
}

TEST_CASE("order: without the index any row of moves leaves the siblings as moving them in a list would, also new ones and where keys have no room") {
    Board b;
    World& w = *b.w;
    std::vector<Id> expected;
    for (int i = 0; i < 6; ++i) {
        expected.push_back(b.place());
        b.set_key(expected.back(), Key(i + 1));
    }
    std::mt19937 random(7);
    const auto any = [&] { return expected[random() % expected.size()]; };
    for (int i = 0; i < 300; ++i) {
        if (i % 30 == 0)
            for (int n = 0; n < 2; ++n) expected.push_back(b.place());
        const Id id = any(), other = any();
        const auto take_out = [&] { std::erase(expected, id); };
        switch (random() % 3) {
        case 0:
            CHECK(order::to_front(w, id));
            take_out();
            expected.push_back(id);
            break;
        case 1:
            CHECK(order::to_back(w, id));
            take_out();
            expected.insert(expected.begin(), id);
            break;
        default:
            CHECK(order::place_above(w, id, other) == (id != other));
            if (id == other) break;
            take_out();
            expected.insert(std::find(expected.begin(), expected.end(), other) + 1, id);
        }
        std::vector<Id> now;
        order::children(w, b.lib.root(), [&](Id kid) { now.push_back(kid); });
        REQUIRE(now == expected);
        if (i % 7 == 0) w.step();
    }
    w.step();
    CHECK(b.stack() == expected);
}

TEST_CASE("order: an entity that comes, goes or moves gives no other a new rank, but for a few beside it where there is no room") {
    Board b;
    World& w = *b.w;
    constexpr size_t kMany = 5000;
    std::vector<Id> all;
    for (size_t i = 0; i < kMany; ++i) all.push_back(b.place());
    w.step();
    std::unordered_map<uint64_t, uint64_t> ranks;
    const auto other_ranks = [&](Id but) {
        size_t changed = 0;
        for (Id id : whole_tree(w)) {
            const uint64_t now = b.lib.order().rank(id);
            const auto [at, fresh] = ranks.try_emplace(id.v, now);
            changed += !fresh && at->second != now && id != but;
            at->second = now;
        }
        return changed;
    };
    other_ranks({});
    const Id made = b.place();
    w.step();
    CHECK(other_ranks(made) == 0);
    REQUIRE(order::place_above(w, b.lib.order(), made, all[kMany / 2]));
    w.step();
    CHECK(other_ranks(made) == 0);
    w.destroy(all[10]);
    w.step();
    CHECK(other_ranks({}) == 0);
    constexpr size_t kThere = 300;
    size_t moved = 0;
    for (size_t i = 0; i < kThere; ++i) {
        const Id id = b.place();
        w.step();
        REQUIRE(order::place_above(w, b.lib.order(), id, all[kMany / 3]));
        w.step();
        moved += other_ranks(id);
    }
    MESSAGE(kThere << " entities put in one place gave " << moved << " others a new rank");
    CHECK(moved < 10 * kThere);
    CHECK(by_rank(w, b.lib.order()) == whole_tree(w));
}

TEST_CASE("order: a full board that arrives in any order, as it does by sync, gives none that is there a new rank") {
    constexpr size_t kArrive = 100000, kAtOnce = 250;
    std::vector<uint32_t> places(kArrive);
    std::iota(places.begin(), places.end(), 1u);
    SUBCASE("from bottom to top") {}
    SUBCASE("from top to bottom") { std::reverse(places.begin(), places.end()); }
    SUBCASE("by chance") { std::shuffle(places.begin(), places.end(), std::mt19937(3)); }
    SUBCASE("every 250th, then those beside them") {
        std::stable_sort(places.begin(), places.end(), [](uint32_t a, uint32_t b) { return a % 250 < b % 250; });
    }
    SUBCASE("the nearest to the middle first, on pages of 20 rows by 20") {
        const auto away = [](uint32_t place) {
            constexpr double kPage = 20, kPages = 16, kMiddle = kPage * kPages / 2;
            const uint32_t page = place / 400, at = place % 400;
            return std::hypot(page % 16 * kPage + at % 20 - kMiddle, page / 16 * kPage + at / 20 - kMiddle);
        };
        std::stable_sort(places.begin(), places.end(), [&](uint32_t a, uint32_t b) { return away(a) < away(b); });
    }
    // The board of another machine has a place itself, among what this machine's own holds.
    for (const bool another : {false, true}) {
        Board b;
        World& w = *b.w;
        const Id board = another ? b.place() : Id{};
        size_t ranked = 0, most = 0;
        uint64_t seen = 0;
        for (size_t i = 0; i < kArrive; ++i) {
            b.set_key(b.place(0, board), order::kMiddle + order::kStep * places[i]);
            if ((i + 1) % kAtOnce) continue;
            w.step();
            const size_t before = ranked;
            REQUIRE(b.lib.order().follow_ranks(seen, [&](Id) { ++ranked; }));
            most = std::max(most, ranked - before);
        }
        MESSAGE(kArrive << " that arrived on " << std::string(another ? "another" : "this") << " machine's board took " << ranked << " ranks, at most " << most << " at once");
        CHECK(most <= 2 * kAtOnce);
        CHECK(ranked == kArrive + another);
        CHECK(ranks_rise(w, b.lib.order()));
    }
}

TEST_CASE("order: groups that are made one after another, each with what is in it, give no other a new rank") {
    constexpr size_t kGroups = 2000, kInEach = 3;
    for (const bool another : {false, true}) {
        Board b;
        World& w = *b.w;
        const Id board = another ? b.place() : Id{};
        size_t ranked = 0;
        uint64_t seen = 0;
        for (size_t i = 0; i < kGroups; ++i) {
            const Id group = b.place(0, board);
            for (size_t n = 0; n < kInEach; ++n) b.place(0, group);
            w.step();
            REQUIRE(b.lib.order().follow_ranks(seen, [&](Id) { ++ranked; }));
        }
        CHECK(ranked == kGroups * (1 + kInEach) + another);
        CHECK(ranks_rise(w, b.lib.order()));
    }
}

TEST_CASE("order: a stroke that an agent deletes and puts back is between the same two again, and no other gets a new rank") {
    Board b;
    World& w = *b.w;
    const Id board = b.place();
    std::vector<Id> strokes;
    for (int i = 0; i < 1000; ++i) strokes.push_back(b.place(0, board));
    w.step();
    const std::vector<Id> before = whole_tree(w);
    REQUIRE(by_rank(w, b.lib.order()) == before);
    uint64_t seen = 0;
    b.lib.order().follow_ranks(seen, [](Id) {});
    w.set_author(Author{0, 7});
    for (const size_t i : {size_t(0), strokes.size() / 2, strokes.size() - 1}) {
        const Placement was = *w.get<Placement>(strokes[i]);
        w.destroy(strokes[i]);
        w.step();
        // Back under its own id, as undo does it.
        REQUIRE(w.create_with_id(strokes[i], board));
        w.set(strokes[i], was);
        w.step();
        std::vector<Id> ranked;
        REQUIRE(b.lib.order().follow_ranks(seen, [&](Id id) { ranked.push_back(id); }));
        CHECK(ranked == std::vector<Id>{strokes[i]});
        CHECK(by_rank(w, b.lib.order()) == before);
    }
}

TEST_CASE("order: while nobody asks for a rank, no more wait for one than there are entities, however often they come, go and change places") {
    constexpr size_t kThere = 1000, kInGroup = 500;
    constexpr int kSteps = 5000;
    Board b;
    World& w = *b.w;
    const Id group = b.place();
    for (size_t i = 0; i < kInGroup; ++i) b.place(0, group);
    std::vector<Id> others;
    while (1 + kInGroup + others.size() < kThere) others.push_back(b.place());
    size_t most = 0;
    for (int i = 0; i < kSteps; ++i) {
        REQUIRE((i % 2 ? order::to_back(w, b.lib.order(), group) : order::to_front(w, b.lib.order(), group)));
        Id& other = others[size_t(i) % others.size()];
        w.destroy(other);
        other = b.place();
        w.step();
        most = std::max(most, b.lib.order().unranked());
    }
    MESSAGE("at most " << most);
    CHECK(most <= kThere);
    CHECK(ranks_rise(w, b.lib.order()));
}

TEST_CASE("order: where there is no rank left above all others, the order stays that of the tree") {
    Board b;
    World& w = *b.w;
    // As far apart as ranks follow keys, until little is left above the last.
    constexpr Key kFar = Key(1) << 81, kLittleLess = Key(1) << 65;
    Key key = order::kMiddle;
    for (int i = 0; i < 65; ++i) {
        b.set_key(b.place(), key);
        key += i < 63 ? kFar : kFar - kLittleLess;
        w.step();
        b.lib.order().rank({});
    }
    for (int i = 0; i < 200; ++i) {
        b.place();
        w.step();
        REQUIRE(ranks_rise(w, b.lib.order()));
    }
}

TEST_CASE("order: the ranks are those of a walk through the whole tree, after each of thousands of random changes") {
    Board b;
    World& w = *b.w;
    std::mt19937 random(11);
    std::vector<Id> all;
    const auto any = [&] { return all[random() % all.size()]; };
    const auto inside = [&](Id id, Id above) {
        for (; id; id = w.parent(id))
            if (id == above) return true;
        return false;
    };
    constexpr int kChanges = 3000;
    for (int i = 0; i < kChanges; ++i) {
        const uint32_t what = random() % 12;
        if (all.size() < 20 || what < 5) {
            all.push_back(b.place(0, all.empty() || what % 2 ? Id{} : any()));
        } else if (what == 5) {
            w.destroy(any());
        } else if (what == 6) {
            const Id id = any(), parent = any();
            if (!inside(parent, id)) w.set_parent(id, parent);
        } else if (what == 7) {
            w.set_parent(any(), b.lib.root());
        } else if (what == 8) {
            const Id id = any();
            if (w.get<Placement>(id)) w.remove<Placement>(id);
            else w.set(id, Placement{});
        } else if (what == 9) {
            order::to_back(w, b.lib.order(), any());
        } else if (what == 10) {
            order::to_front(w, b.lib.order(), any());
        } else {
            order::place_above(w, b.lib.order(), any(), any());
        }
        // Several changes in some steps, one in others.
        if (random() % 3) continue;
        w.step();
        std::erase_if(all, [&](Id id) { return !w.alive(id); });
        const std::vector<Id> expected = whole_tree(w);
        REQUIRE(by_rank(w, b.lib.order()) == expected);
        for (size_t n = 1; n < expected.size(); ++n) REQUIRE(b.lib.order().rank(expected[n - 1]) < b.lib.order().rank(expected[n]));
    }
}
