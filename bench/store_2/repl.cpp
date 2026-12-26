// The same query loops compiled into this program and by Clang-REPL, run on one world by turns. Args: the engine library, the loops' text, entities.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include "agent/engine.hpp"
#include "davinci/world.hpp"

#define NAME(f) core_##f
#include "repl_structs.inc"
DV_FIELDS(Place, x, y, z, rot, sx, sy)
DV_FIELDS(Box, minx, miny, maxx, maxy)
DV_FIELDS(Picked, by)
DV_SPARSE(Picked)
#include "repl_loops.inc"

using namespace dv;

namespace {
std::vector<board_process::Record> g_records;
const TypeDesc* compiled_layout(std::string_view cxx_name) {
    for (const board_process::Record& r : g_records)
        if (r.cxx_name == cxx_name) return &r.desc;
    return nullptr;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    std::string error;
    auto engine = board_process::load_engine(argv[1], board_process::default_engine_options(), &error).release();
    if (!engine) return std::fprintf(stderr, "%s\n", error.c_str()), 1;
    std::string source = "#include \"davinci/world.hpp\"\n#define NAME(f) repl_##f\n";
    for (int i : {2, 3}) {
        std::ifstream f(argv[i]);
        std::stringstream text;
        text << f.rdbuf();
        source += text.str();
    }
    const board_process::Compiled c = engine->compile(source);
    if (!c.ok) return std::fprintf(stderr, "%s\n", c.diagnostics.c_str()), 1;
    g_records = c.records;
    set_compiled_layouts(compiled_layout);

    const uint32_t n = uint32_t(std::atoi(argv[4]));
    auto world = World::create(0);
    World& w = *world;
    for (uint32_t i = 0; i < n; ++i) {
        const Id e = w.create();
        w.set(e, Place{float(i), 1, 0, 0, 1, 1});
        w.set(e, Box{});
        if (i % 10 == 0) w.set(e, Picked{i});
    }
    w.step();
    using Loop = void(World*, float*);
    struct Pair {
        const char* name;
        Loop* loops[2];
        std::vector<double> us[2];
    };
#define PAIR(f) Pair{#f, {&core_##f, reinterpret_cast<Loop*>(engine->symbol("repl_" #f))}, {}}
    std::vector<Pair> pairs{PAIR(read), PAIR(write), PAIR(write_from_another), PAIR(tracked), PAIR(mixed), PAIR(sparse)};
    volatile float sink = 0;
    for (int round = 0; round < 60; ++round)
        for (Pair& p : pairs)
            for (int k = 0; k < 2; ++k) {
                const int which = (k + round) % 2;
                if (!p.loops[which]) return std::fprintf(stderr, "no %s\n", p.name), 1;
                float sum = 0;
                const auto t = std::chrono::steady_clock::now();
                p.loops[which](&w, &sum);
                const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count();
                sink = sum;
                w.step();
                if (round >= 10) p.us[which].push_back(us);
            }
    for (Pair& p : pairs)
        for (int which = 0; which < 2; ++which) {
            std::sort(p.us[which].begin(), p.us[which].end());
            std::printf("RESULT store %s_%s p50_us=%.2f\n", p.name, which ? "repl" : "core", p.us[which][p.us[which].size() / 2]);
        }
    std::fflush(stdout);
    std::_Exit(0);
}
