// A table growing to millions of rows: the worst single step while it grows, then whole-column passes over it.
//   bench_store_growth [--rows 4000000] [--step 10000]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "davinci/arena.hpp"
#include "davinci/store.hpp"
#include "davinci/world.hpp"

using namespace dv;

namespace {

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

struct V2 {
    float x, y, z, w;
};

TypeId add_type(Store* s, const char* name, uint32_t size) {
    TypeDesc d;
    d.name = name;
    d.size = size;
    d.align = 4;
    d.fields.push_back({"bytes", 0, size, 1, Scalar::Bytes});
    return s->register_type(d);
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
    Arena* arena = Arena::create_private(World::kDefaultReserve);
    Store* s = Store::create(arena, 0);
    TypeId place = add_type(s, "bench.Placement", 96), pos = add_type(s, "bench.Pos", sizeof(V2)), vel = add_type(s, "bench.Vel", sizeof(V2)),
           flag = add_type(s, "bench.Flag", 4);
    std::vector<TypeId> key{place, pos, vel, flag};
    std::sort(key.begin(), key.end());
    uint32_t table = s->table_for(key.data(), uint32_t(key.size()));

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
                rows_at[order[3]], double(s->index.bytes()) / 1e6);

    const Table& tb = s->tables[table];
    auto column = [&](TypeId t) { return tb.cols[s->col_index[size_t(table) * s->stride + t]].data; };
    std::vector<double> read, write, query;
    for (int rep = 0; rep < 11; ++rep) {
        auto* p = reinterpret_cast<const V2*>(column(pos));
        Timer r;
        float sum = 0;
        for (uint32_t i = 0; i < tb.rows; ++i) sum += p[i].x;
        read.push_back(r.us() * 1000 / tb.rows);
        g_sink = sum;
        auto* w = reinterpret_cast<V2*>(column(pos));
        auto* v = reinterpret_cast<const V2*>(column(vel));
        Timer u;
        for (uint32_t i = 0; i < tb.rows; ++i) w[i].x += v[i].x + 1;
        write.push_back(u.us() * 1000 / tb.rows);
        auto* pl = reinterpret_cast<const float*>(column(place));
        Timer q;
        float acc = 0;
        for (uint32_t i = 0; i < tb.rows; ++i) acc += pl[size_t(i) * 24] + p[i].y;
        query.push_back(q.us() * 1000 / tb.rows);
        g_sink = acc;
    }
    std::printf("whole-column passes (ns per row, median of 11): read one column %.3f, read two and write one %.3f, "
                "read a 96-byte column and another %.3f\n",
                median(read), median(write), median(query));
    std::printf("arena: %.1f MB in the heap, %.1f MB of ranges\n", double(arena->used()) / 1e6, double(arena->range_bytes()) / 1e6);
    Arena::destroy(arena);
    return 0;
}
