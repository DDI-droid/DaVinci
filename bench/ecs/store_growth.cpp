// A table growing to millions of rows, passes over its columns and through queries, loops in agents' code, steps with observers, moves among siblings, then a board of 1M. Args: --rows --step.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "davinci/arena.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/store.hpp"
#include "davinci/world.hpp"

using namespace dv;

namespace bench {
struct Placement {
    float m[24];
};
struct Pos {
    float x, y, z, w;
};
struct Vel {
    float x, y, z, w;
};
struct Flag {
    uint32_t on;
};
} // namespace bench

DV_FIELDS(bench::Placement, m)
DV_FIELDS(bench::Pos, x, y, z, w)
DV_FIELDS(bench::Vel, x, y, z, w)
DV_FIELDS(bench::Flag, on)

namespace {

using bench::Flag;
using bench::Placement;
using bench::Pos;
using bench::Vel;

volatile float g_sink;

struct Timer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double us() const { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); }
};

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}
double pct(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[std::min(v.size() - 1, size_t(p * double(v.size())))];
}

template <class... Cs> uint32_t table_of(World& w) {
    std::vector<TypeId> key{w.type<Cs>()...};
    std::sort(key.begin(), key.end());
    return w.store().table_for(key.data(), uint32_t(key.size()));
}

// One pass through each of a query's loops over every entity with Pos and Vel.
template <class Move> void query_passes(World& w, const char* what, int reps, Move move) {
    auto q = w.query<Pos, const Vel>();
    const size_t rows = q.count();
    std::vector<double> chunk, each, tracked;
    for (int rep = 0; rep < reps; ++rep) {
        Timer c;
        q.each_chunk([move](size_t n, const Id*, Pos* p, const Vel* v) {
            for (size_t i = 0; i < n; ++i) move(p[i], v[i]);
        });
        chunk.push_back(c.us() * 1000 / double(rows));
        Timer e;
        q.each([move](Id, Pos& p, const Vel& v) { move(p, v); });
        each.push_back(e.us() * 1000 / double(rows));
        Timer t;
        q.each_tracked([move](Id, Mut<Pos> p, const Vel& v) { move(*p, v); });
        tracked.push_back(t.us() * 1000 / double(rows));
    }
    std::printf("query over %zu rows, %s (ns per row, median of %d): each_chunk %.3f, each %.3f, each_tracked %.3f\n", rows, what, reps, median(chunk),
                median(each), median(tracked));
}

void query_passes(World& w, int reps) {
    query_passes(w, "read two and write one", reps, [](Pos& p, const Vel& v) { p.x += v.x + 1; });
    query_passes(w, "move by all of Vel", reps, [](Pos& p, const Vel& v) {
        p.x += v.x;
        p.y += v.y;
        p.z += v.z;
        p.w += v.w;
    });
}

// A loop over n Placements that moves one: DaVinci's own, and one in agents' code with the end of its turn.
void loops_of_agents(uint32_t n) {
    constexpr int kReps = 1001;
    auto home = World::create(0);
    World agents(&home->store());
    const uint32_t table = table_of<Placement>(*home);
    Id moved;
    for (uint32_t i = 0; i < n; ++i) {
        const Id id = home->store().create_in(table);
        if (i == n / 2) moved = id;
    }
    agents.set_deferred(true);
    size_t changed = 0;
    const auto drain = [&] {
        changed = 0;
        home->store().drain_changes([&](Id, TypeId, const void*) { ++changed; });
    };
    drain();
    const auto loop = [&](World& w) {
        std::vector<double> us;
        for (int rep = 0; rep < kReps; ++rep) {
            Timer t;
            w.query<Placement>().each([&](Id e, Placement& p) {
                if (e == moved) p.m[0] += 1;
            });
            if (w.deferred()) w.end_turn();
            us.push_back(t.us());
            drain();
        }
        return median(us);
    };
    const double own = loop(*home);
    const size_t own_changed = changed;
    const double theirs = loop(agents);
    std::printf("a loop over %u Placements that moves one (us, median of %d): DaVinci's own %.2f, %zu count as changed; in agents' code %.2f, %zu count as changed\n", n,
                kReps, own, own_changed, theirs, changed);
}

// A step whose one system goes over n Placements and changes some of them, with observers of its own.
template <class Observe> void step_over(uint32_t n, uint32_t changes, const char* what, Observe observe) {
    constexpr int kReps = 301;
    auto w = World::create(0);
    const uint32_t table = table_of<Placement, Pos>(*w);
    for (uint32_t i = 0; i < n; ++i) w->store().create_in(table);
    w->system("loop", [=](World& wd) {
        uint32_t left = changes;
        wd.query<Placement>().each([&](Id, Placement& p) {
            if (!left) return;
            --left;
            p.m[0] += 1;
        });
    });
    w->step();
    size_t heard = 0;
    Timer adding;
    observe(*w, heard);
    const double add = adding.us();
    std::vector<double> us;
    for (int rep = 0; rep < kReps; ++rep) {
        Timer t;
        w->step();
        us.push_back(t.us());
    }
    std::printf("a step over %u Placements, %u changed, %s: %.1f us (median of %d), %zu heard a step; the observer took %.1f us to add\n", n, changes, what,
                median(us), kReps, heard / kReps, add);
}

void steps_with_observers(uint32_t n) {
    const auto none = [](World&, size_t&) {};
    const auto of_another = [](World& w, size_t& heard) { w.on_set<Vel>([&](World&, Id, const Vel&) { ++heard; }); };
    const auto of_it = [](World& w, size_t& heard) { w.on_set<Placement>([&](World&, Id, const Placement&) { ++heard; }); };
    step_over(n, n, "no observer", none);
    step_over(n, n, "one of another component", of_another);
    step_over(n, 0, "one of theirs", of_it);
    step_over(n, 1, "one of theirs", of_it);
    step_over(n, n, "one of theirs", of_it);
}

// Steps that make and delete 10,000 entities on a board of n, with observers as the library has: of new Placements, and of another component set and removed.
void steps_that_make(uint32_t n) {
    constexpr uint32_t kSome = 10000;
    constexpr int kReps = 101;
    auto w = World::create(0);
    const uint32_t table = table_of<Placement, Pos, Vel>(*w);
    for (uint32_t i = 0; i < n; ++i) w->store().create_in(table);
    w->step();
    size_t heard = 0;
    w->on_add<Placement>("order", [&](World&, Id) { ++heard; });
    w->on_set<Flag>([&](World&, Id, const Flag&) { ++heard; });
    w->on_remove<Flag>([&](World&, Id, auto&&...) { ++heard; });
    std::vector<double> make, take;
    std::vector<Id> made(kSome);
    for (int rep = 0; rep < kReps; ++rep) {
        for (Id& id : made) id = w->store().create_in(table);
        Timer m;
        w->step();
        make.push_back(m.us());
        for (const Id id : made) w->destroy(id);
        Timer t;
        w->step();
        take.push_back(t.us());
    }
    std::printf("the step after 10000 of %u entities were made: %.1f us, deleted: %.1f us (medians of %d), %zu heard a step\n", n, median(make), median(take),
                kReps, heard / kReps);
}

// Everything on a board is deleted, with an observer of a component that goes with it.
void clearing(uint32_t n) {
    constexpr int kReps = 21;
    auto w = World::create(0);
    const uint32_t table = table_of<Placement, Pos, Vel>(*w);
    size_t heard = 0;
    w->on_remove<Placement>([&](World&, Id, auto&&...) { ++heard; });
    std::vector<double> deleting, stepping;
    std::vector<Id> all(n);
    for (int rep = 0; rep < kReps; ++rep) {
        for (Id& id : all) id = w->store().create_in(table);
        w->step();
        Timer d;
        for (const Id id : all) w->destroy(id);
        deleting.push_back(d.us());
        Timer s;
        w->step();
        stepping.push_back(s.us());
    }
    std::printf("%u entities deleted, one observer of what goes: %.1f us to delete, %.1f us for the step (medians of %d), %zu heard a step\n", n, median(deleting),
                median(stepping), kReps, heard / kReps);
}

// An entity's moves among n siblings, as the board does them for a turn of agents' code: one, and ten in one turn.
void moves_among(uint32_t n) {
    constexpr int kReps = 21;
    auto w = World::create(0);
    const Id list = w->create();
    std::vector<Id> kids;
    for (uint32_t i = 0; i < n; ++i) {
        dv::Placement p;
        order::set_key(p, order::kMiddle + order::Key(i) * order::kStep);
        kids.push_back(w->create(list));
        w->set(kids.back(), p);
    }
    w->step();
    const auto measure = [&](const char* what, auto&& move) {
        std::printf("%s among %u siblings (us a turn, median of %d):", what, n, kReps);
        for (const uint32_t calls : {1u, 10u}) {
            std::vector<double> us;
            for (int rep = 0; rep < kReps; ++rep) {
                Timer t;
                for (uint32_t i = 0; i < calls; ++i) move(kids[(uint32_t(rep) * 997 + i * 9973) % n], kids[(uint32_t(rep) * 7919 + i * 104729 + 1) % n]);
                us.push_back(t.us());
                w->step();
            }
            std::printf(" %u call%s %.1f", calls, calls == 1 ? "" : "s", median(us));
        }
        std::printf("\n");
    };
    measure("to_front", [&](Id id, Id) { order::to_front(*w, id); });
    measure("to_back", [&](Id id, Id) { order::to_back(*w, id); });
    measure("place_above", [&](Id id, Id below) { order::place_above(*w, id, below); });
}

// A board of `n` entities, 10,000 of them moving; 10,000 more are created and destroyed, every other time by ids looked up first.
void board(uint32_t n) {
    constexpr uint32_t kSome = 10000, kParents = 1000;
    auto w = World::create(0);
    Store& s = w->store();
    const uint32_t still = table_of<Placement, Pos>(*w), moving = table_of<Placement, Pos, Vel>(*w);
    std::vector<Id> parents, made(kSome);
    for (uint32_t i = 0; i < n; ++i) {
        const Id id = s.create_in(i % (n / kSome) ? still : moving);
        if (i < kParents) parents.push_back(id);
    }
    auto drain = [&] {
        s.drain_log([](const StructOp&) {});
        s.drain_changes([](Id, TypeId, const void*) {});
    };
    drain();
    std::printf("== a board of %u entities ==\n", n);
    query_passes(*w, 201);
    std::vector<double> fresh, looked_up, destroyed;
    for (int rep = 0; rep < 202; ++rep) {
        const bool look_up = rep % 2;
        Timer c;
        for (uint32_t i = 0; i < kSome; ++i) {
            const Id parent = parents[i % kParents];
            if (look_up) s.create_in_with_id(made[i] = s.new_id(), still, parent);
            else made[i] = s.create_in(still, parent);
        }
        (look_up ? looked_up : fresh).push_back(c.us());
        Timer d;
        for (Id id : made) s.destroy(id);
        destroyed.push_back(d.us());
        drain();
    }
    std::printf("%u entities (us, median of %zu): create %.0f, create with the id looked up first %.0f, destroy %.0f\n", kSome, fresh.size(),
                median(fresh), median(looked_up), median(destroyed));
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    uint32_t rows = 4000000, step = 10000;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        uint32_t v = uint32_t(std::strtoul(argv[i + 1], nullptr, 10));
        if (a == "--rows") rows = v;
        else if (a == "--step") step = v;
    }
    auto w = World::create(0);
    Store* s = &w->store();
    const uint32_t table = table_of<bench::Placement, Pos, Vel, Flag>(*w);

    std::vector<double> steps;
    std::vector<uint32_t> rows_at;
    for (uint32_t made = 0; made < rows;) {
        Timer t;
        for (uint32_t j = 0; j < step && made < rows; ++j, ++made) s->create_in(table);
        steps.push_back(t.us());
        rows_at.push_back(made);
        s->drain_log([](const StructOp&) {});
    }
    s->drain_changes([](Id, TypeId, const void*) {});
    std::vector<size_t> order(steps.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return steps[a] > steps[b]; });
    std::vector<double> worst;
    for (size_t i : order) worst.push_back(steps[i]);
    std::printf("== a table of %u rows, 4 columns (96, 16, 16, 4 bytes), %u rows created per step ==\n", rows, step);
    std::printf("growth (ms): worst step %.2f, next worst %.2f %.2f %.2f, p99 %.2f, median %.3f\n", worst[0] / 1000, worst[1] / 1000,
                worst[2] / 1000, worst[3] / 1000, pct(steps, 0.99) / 1000, median(steps) / 1000);
    std::printf("rows when the four worst steps ended: %u %u %u %u; id table %.1f MB\n", rows_at[order[0]], rows_at[order[1]], rows_at[order[2]],
                rows_at[order[3]], double(s->id_table.bytes()) / 1e6);

    const Table& tb = s->tables[table];
    auto column = [&](TypeId t) { return tb.cols[s->col_index[size_t(table) * s->stride + t]].data; };
    std::vector<double> read, write, query;
    for (int rep = 0; rep < 11; ++rep) {
        auto* p = reinterpret_cast<const Pos*>(column(w->type<Pos>()));
        Timer r;
        float sum = 0;
        for (uint32_t i = 0; i < tb.rows; ++i) sum += p[i].x;
        read.push_back(r.us() * 1000 / tb.rows);
        g_sink = sum;
        auto* to = reinterpret_cast<Pos*>(column(w->type<Pos>()));
        auto* v = reinterpret_cast<const Vel*>(column(w->type<Vel>()));
        Timer u;
        for (uint32_t i = 0; i < tb.rows; ++i) to[i].x += v[i].x + 1;
        write.push_back(u.us() * 1000 / tb.rows);
        auto* pl = reinterpret_cast<const float*>(column(w->type<bench::Placement>()));
        Timer q;
        float acc = 0;
        for (uint32_t i = 0; i < tb.rows; ++i) acc += pl[size_t(i) * 24] + p[i].y;
        query.push_back(q.us() * 1000 / tb.rows);
        g_sink = acc;
    }
    std::printf("whole-column passes (ns per row, median of 11): read one column %.3f, read two and write one %.3f, "
                "read a 96-byte column and another %.3f\n",
                median(read), median(write), median(query));
    query_passes(*w, 11);
    std::printf("arena: %.1f MB in the heap, %.1f MB of ranges\n", double(s->arena->used()) / 1e6, double(s->arena->range_bytes()) / 1e6);
    w.reset();
    for (uint32_t n : {1000u, 10000u}) loops_of_agents(n);
    steps_with_observers(100000);
    moves_among(100000);
    steps_that_make(1000000);
    clearing(100000);
    board(1000000);
    return 0;
}
