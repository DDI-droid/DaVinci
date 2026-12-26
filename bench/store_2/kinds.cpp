// Every kind of query, and writing and collecting through the World, on a board made in one go and on one left by ink.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "davinci/world.hpp"

struct Place {
    float x, y, z, rot, sx, sy;
};
struct Box {
    float minx, miny, maxx, maxy;
};
struct Speed {
    float x, y;
};
struct Locked {};
struct Picked {
    uint32_t by;
};
DV_FIELDS(Place, x, y, z, rot, sx, sy)
DV_FIELDS(Box, minx, miny, maxx, maxy)
DV_FIELDS(Speed, x, y)
DV_TAG(Locked)
DV_FIELDS(Picked, by)
DV_SPARSE(Picked)

using namespace dv;

namespace {

volatile float g_sink;

struct Rng {
    uint64_t s = 42;
    uint32_t below(uint32_t n) {
        s ^= s >> 12, s ^= s << 25, s ^= s >> 27;
        return uint32_t(((s * 2685821657736338717ull) >> 32) * uint64_t(n) >> 32);
    }
};

struct Row {
    std::string name;
    std::vector<double> us;
};
std::vector<Row> g_rows;

struct Timer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double us() const { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); }
};

struct Bench {
    std::unique_ptr<World> world = World::create(0);
    World& w = *world;
    Store& s = w.store();
    std::vector<Id> ids;
    std::vector<uint32_t> cold, some;
    bool record = false;

    Bench(uint32_t n, bool ink) {
        if (const char* shift = std::getenv("SHIFT")) s.arena->alloc(std::strtoull(shift, nullptr, 10));
        const TypeId place = w.type<Place>(), box = w.type<Box>(), speed = w.type<Speed>(), locked = w.type<Locked>();
        auto table = [&](std::vector<TypeId> t) {
            std::sort(t.begin(), t.end());
            return s.table_for(t.data(), uint32_t(t.size()));
        };
        const uint32_t tables[4] = {table({place, box}), table({place, box, speed}), table({place, box, locked}), table({place, box, speed, locked})};
        const uint32_t chunk = table({box});
        std::vector<Id> going, last;
        while (ids.size() < n || !last.empty()) {
            for (int j = 0; j < 1000 && ids.size() < n; ++j) {
                const uint32_t i = uint32_t(ids.size());
                ids.push_back(s.create_in(tables[(i % 100 == 0) + 2 * (i % 7 == 0)]));
                for (int k = 0; ink && k < 8; ++k) going.push_back(s.create_in(chunk));
            }
            for (Id e : last) s.destroy(e);
            last.swap(going);
            going.clear();
            w.step();
        }
        for (uint32_t i = 0; i < n; ++i) {
            *w.write<Place>(ids[i]) = {float(i), 1, 0, 0, 1, 1};
            if (i % 10 == 0) w.set(ids[i], Picked{i});
        }
        Rng r;
        for (int i = 0; i < 100000; ++i) cold.push_back(r.below(n));
        for (int i = 0; i < 10000; ++i) some.push_back(r.below(n));
        settle();
    }
    void settle() {
        w.step_changes();
        w.step();
    }
    template <class F> void time(const char* name, F&& f) {
        Timer t;
        f();
        const double us = t.us();
        if (!record) return;
        auto at = std::find_if(g_rows.begin(), g_rows.end(), [&](const Row& r) { return r.name == name; });
        if (at == g_rows.end()) at = g_rows.insert(at, Row{name, {}});
        at->us.push_back(us);
    }

    void frame() {
        float sum = 0;
        time("each_read", [&] { w.query<const Place>().each([&](Id, const Place& p) { sum += p.x; }); });
        time("each_read_two", [&] { w.query<const Place, const Box>().each([&](Id, const Place& p, const Box& b) { sum += p.x + b.minx; }); });
        time("each_read_without_a_tag", [&] { w.query<const Place>().without<Locked>().each([&](Id, const Place& p) { sum += p.x; }); });
        time("each_write", [&] { w.query<Place>().each([](Id, Place& p) { p.x += 1; }); });
        time("collect_all", [&] { w.step_changes(); });
        settle();
        time("each_write_from_another", [&] {
            w.query<const Place, Box>().each([](Id, const Place& p, Box& b) { b = {p.x - 1, p.y - 1, p.x + 1, p.y + 1}; });
        });
        settle();
        time("each_write_one_in_100", [&] { w.query<Place, const Speed>().each([](Id, Place& p, const Speed& v) { p.x += v.x; }); });
        time("collect_one_in_100", [&] { w.step_changes(); });
        settle();
        time("each_chunk_write", [&] {
            w.query<Place>().each_chunk([](size_t n, const Id*, Place* p) {
                for (size_t i = 0; i < n; ++i) p[i].x += 1;
            });
        });
        settle();
        time("each_tracked_write_all", [&] { w.query<Place>().each_tracked([](Id, Mut<Place> p) { p->x += 1; }); });
        settle();
        time("each_tracked_write_1_in_64", [&] {
            uint32_t i = 0;
            w.query<Place>().each_tracked([&](Id, Mut<Place> p) {
                if ((i++ & 63) == 0) p->x += 1;
            });
        });
        settle();
        time("mixed_read", [&] { w.query<const Place, const Picked>().each([&](Id, const Place& p, const Picked& by) { sum += p.x + float(by.by); }); });
        time("mixed_write", [&] { w.query<Place, const Picked>().each([](Id, Place& p, const Picked&) { p.x += 1; }); });
        settle();
        time("mixed_without", [&] { w.query<const Place>().without<Picked>().each([&](Id, const Place& p) { sum += p.x; }); });
        time("sparse_read", [&] { w.query<const Picked>().each([&](Id, const Picked& p) { sum += float(p.by); }); });
        time("sparse_write", [&] { w.query<Picked>().each([](Id, Picked& p) { p.by += 1; }); });
        time("collect_sparse", [&] { w.step_changes(); });
        settle();

        time("get_by_id_100k", [&] {
            for (uint32_t i : cold) sum += w.get<Place>(ids[i])->x;
        });
        time("get_sparse_or_none_by_id_100k", [&] {
            for (uint32_t i : cold)
                if (const Picked* p = w.get<Picked>(ids[i])) sum += float(p->by);
        });
        time("write_by_id_10k", [&] {
            for (uint32_t i : some) w.write<Place>(ids[i])->x += 1;
        });
        time("collect_10k", [&] { w.step_changes(); });
        settle();
        time("set_by_id_10k", [&] {
            for (uint32_t i : some) w.set(ids[i], Place{1, 2, 3, 4, 5, 6});
        });
        settle();
        time("collect_nothing_1000_times", [&] {
            for (int i = 0; i < 1000; ++i) w.collect(Author{});
        });
        time("write_and_collect_one_1000_times", [&] {
            for (int i = 0; i < 1000; ++i) {
                w.write<Place>(ids[some[size_t(i)]])->x += 1;
                w.collect(Author{});
            }
        });
        settle();
        time("idle_step_100_times", [&] {
            for (int i = 0; i < 100; ++i) w.step();
        });
        time("add_and_remove_a_table_component_10k", [&] {
            for (uint32_t i : some) w.set(ids[i], Speed{1, 1});
            for (uint32_t i : some) w.remove<Speed>(ids[i]);
        });
        settle();
        // Back as it was: 1 in 100 has a speed.
        for (uint32_t i : some)
            if (i % 100 == 0) w.set(ids[i], Speed{1, 1});
        settle();
        g_sink = sum;
    }
};

} // namespace

int main(int argc, char** argv) {
    const uint32_t n = argc > 1 ? uint32_t(std::atoi(argv[1])) : 100000;
    const bool ink = argc > 2 && std::string(argv[2]) == "ink";
    const int frames = argc > 3 ? std::atoi(argv[3]) : 40;
    Bench b(n, ink);
    for (int f = 0; f < 5; ++f) b.frame();
    b.record = true;
    for (int f = 0; f < frames; ++f) b.frame();
    for (Row& r : g_rows) {
        std::sort(r.us.begin(), r.us.end());
        std::printf("RESULT store %s p50_us=%.2f\n", r.name.c_str(), r.us[r.us.size() / 2]);
    }
    return 0;
}
