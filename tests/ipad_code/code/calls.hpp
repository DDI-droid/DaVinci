#pragma once
#include "davinci/bulk.hpp"
#include "davinci/framework.hpp"

namespace fight {
struct Health {
    double points = 10;
    int32_t hits = 0;
};
struct Shield {
    float strength = 1;
};
struct Marked {};
struct Frozen {};
struct Hit {
    float force = 0;
    dv::Id by;
};
// What the code saw, kept on the board's root.
struct Seen {
    int32_t shields = 0, unmarked = 0, thawed = 0, marked = 0, children = 0, last = 0;
    uint64_t step = 0, board_step = 0;
    dv::Id parent, first_child;
    float bulk = 0;
    int32_t picked = 0, in_boxes = 0;
};
} // namespace fight

DV_FIELDS(fight::Health, points, hits)
DV_FIELDS(fight::Shield, strength)
DV_SPARSE(fight::Shield)
DV_TAG(fight::Marked)
DV_SPARSE(fight::Marked)
DV_TAG(fight::Frozen)
DV_FIELDS(fight::Hit, force, by)
DV_LOCAL(fight::Hit)
DV_FIELDS(fight::Seen, shields, unmarked, thawed, marked, children, last, step, board_step, parent, first_child, bulk, picked, in_boxes)

// Every kind of loop, one inside another too, where what is written through one name is read through another.
inline void loops(dv::World& w, fight::Seen& seen) {
    using namespace fight;
    w.query<Health, const Shield>().each([&](dv::Id, Health& h, const Shield& s) {
        h.points += s.strength;
        ++seen.shields;
    });
    w.query<const Health>().without<Marked>().each([&](dv::Id, const Health&) { ++seen.unmarked; });
    seen.thawed = int32_t(w.query<const Health>().without<Frozen>().count());
    w.query<const Marked, Shield>().each([&](dv::Id id, const Marked&, Shield& s) {
        s.strength *= 0.5f;
        if (auto h = w.read<Health>(id)) seen.marked += h->hits;
    });
    w.query<Health, dv::Placement>().each_tracked([](dv::Id, dv::Mut<Health> h, dv::Mut<dv::Placement> p) {
        if (h.get().points > 10) p->pos.x += h.get().points;
    });
    w.query<Health>().each([&](dv::Id a, Health& mine) {
        w.query<Health>().each([&](dv::Id b, Health& theirs) {
            if (a == b) return;
            theirs.points = 0.5 * theirs.points + 0.25 * mine.points;
            mine.points += 0.125;
        });
        w.write<Health>(a)->hits += 1;
        if (mine.hits % 3 == 0) w.set(a, Health{mine.points * 0.5, mine.hits});
        if (w.has<Shield>(a)) w.write<Shield>(a)->strength += float(mine.points) * 0.001f;
    });
    w.query<Health, const dv::Placement>().each_chunk([](size_t n, const dv::Id*, Health* h, const dv::Placement* p) {
        for (size_t i = 1; i < n; ++i) h[i].points += p[i - 1].pos.x * 0.0625;
    });
}

// Everything that changes which entities there are and what they have.
inline void structure(dv::World& w, dv::Id root, fight::Seen& seen) {
    using namespace fight;
    const dv::Id group = *w.kids(root).begin();
    seen.parent = w.parent(group);
    seen.children = int32_t(w.kids(group).size());
    w.children(group, [&](dv::Handle child) {
        if (!seen.first_child) seen.first_child = child;
    });
    dv::Id second, third;
    int32_t at = 0;
    for (const dv::Id child : w.kids(group)) {
        if (++at == 2) second = child;
        if (at == 3) third = child;
    }
    const dv::Id made = w.create(group);
    w.set(made, Health{double(made.counter() % 100), 7});
    w.set(made, dv::Placement{});
    w.add<Marked>(made);
    const dv::Id twin = w.copy(second);
    w.remove<Shield>(second);
    w.set(third, Shield{3});
    w.set_parent(third, root);
    w.send(second, Hit{2.5f, made});
    w.send(twin, Hit{1.5f, second});
    if (w.alive(seen.first_child)) w.destroy(seen.first_child);
}

// What starts with what: a component added, one added over a value, and a copy of an entity that this turn makes.
inline void beginnings(dv::World& w) {
    const dv::Id root = dv::root(w), added = w.create(root), given = w.create(root);
    w.add<fight::Health>(added);
    w.set(given, fight::Health{3, 1});
    w.add<fight::Health>(given);
    w.copy(added);
}

// A component taken off and given again, when the code has read its value before.
inline void again(dv::World& w) {
    std::vector<dv::Id> ids;
    w.query<fight::Health>().each([&](dv::Id id, fight::Health&) { ids.push_back(id); });
    for (size_t i = 0; i < ids.size(); ++i) {
        w.remove<fight::Health>(ids[i]);
        if (i % 2) w.set(ids[i], fight::Health{5, 5});
        else w.add<fight::Health>(ids[i]);
    }
}

// A system that takes its queries, and Commands for every kind of change; none of these is there before it has run.
inline void by_queries(dv::Query<fight::Health> all, dv::Query<const fight::Marked, fight::Shield> marked, dv::Commands& c) {
    using namespace fight;
    std::vector<dv::Id> ids;
    all.par_each([](dv::Id, Health& h) { h.points += 1; });
    all.each([&](dv::Id id, Health&) { ids.push_back(id); });
    marked.each([&](dv::Id id, const Marked&, Shield& s) {
        s.strength += 1;
        c.remove<Marked>(id);
    });
    c.set(ids[1], Health{50, 1});
    double before = 0;
    all.each([&](dv::Id, Health& h) { before = before * 0.5 + h.points; });
    const dv::Id made = c.create(ids[0], Health{before, 2}, Shield{4}), bare = c.create();
    c.set(ids[2], Shield{2});
    c.remove<Shield>(ids[2]);
    c.set_parent(bare, made);
    c.send(ids[1], Hit{1, made});
    c.destroy(ids.back());
}

// The bulk operations that bodies.hpp doesn't use.
inline void columns(fight::Seen& seen) {
    using namespace dv::bulk;
    std::vector<float> values(64), more(64), out(64);
    for (size_t i = 0; i < values.size(); ++i) {
        values[i] = float(i) - 20;
        more[i] = 1 + float(i % 7);
    }
    const F32 a{values.data(), 64}, b{more.data(), 64}, o{out.data(), 64};
    mul(o, a, b);
    div(o, o, b);
    add(o, o, b);
    fill(b, 4);
    sqrt(b, b);
    add(o, o, b);
    std::vector<int32_t> below(64);
    seen.picked = int32_t(select_idx({below.data(), below.size()}, a, 0));
    copy(b, o);
    Grid grid;
    grid.build(a, a, o, o, 8);
    std::vector<int32_t> points{-1}, boxes{-1};
    grid.pairs(b, b, {}, points, boxes);
    for (const int32_t box : boxes) seen.in_boxes += box;
    seen.bulk = sum(o);
}

inline void every_call(dv::World& w) {
    const dv::Id root = dv::root(w);
    fight::Seen seen = *w.read<fight::Seen>(root);
    seen.first_child = {};
    loops(w, seen);
    structure(w, root, seen);
    columns(seen);
    seen.step = w.step_number();
    seen.board_step = w.board_step();
    w.set(root, seen);
}
