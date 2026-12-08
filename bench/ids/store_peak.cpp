// A board that peaks and is cleared: the worst step and resident memory at each stage, and whether it grows back in place.
//   bench_store_peak [--n 10000000] [--step 10000] [--quiet 600] [--shared]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "davinci/arena.hpp"
#include "davinci/store.hpp"
#include "davinci/world.hpp"

using namespace dv;

namespace {

struct Timer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double ms() const { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
};

double pct(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[std::min(v.size() - 1, size_t(p * double(v.size())))];
}

// Linux: the resident set. Apple: the resident size and the physical footprint, which iOS counts against an app's limit.
struct Resident {
    double rss = 0, footprint = 0;
};
Resident resident() {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, task_info_t(&info), &count);
    return {double(info.resident_size) / 1e6, double(info.phys_footprint) / 1e6};
#else
    long size = 0, pages = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &size, &pages) != 2) pages = 0;
        std::fclose(f);
    }
    double mb = double(pages) * double(sysconf(_SC_PAGESIZE)) / 1e6;
    return {mb, mb};
#endif
}

// The end of a board step as World::step does it: the store's give-back, where it has one, then the step count.
template <class S> void end_step(S* s) {
    s->drain_log([](const StructOp&) {});
    s->drain_orphans([](const Orphan&) {});
    s->drain_changes([](Id, TypeId, const void*) {});
    if constexpr (requires { s->give_back(); }) s->give_back();
    ++s->step;
}

TypeId add_type(Store* s, const char* name, uint32_t size, Storage st) {
    TypeDesc d;
    d.name = name;
    d.size = size;
    d.align = 4;
    d.storage = st;
    d.fields.push_back({"bytes", 0, size, 1, Scalar::Bytes});
    return s->register_type(d);
}

struct Board {
    Arena* arena;
    Store* s;
    TypeId sel;
    uint32_t table;
    std::vector<Id> live;
    uint64_t next = 1;
    uint64_t rng = 0x9E3779B97F4A7C15ull;

    explicit Board(Arena* a) : arena(a), s(Store::create(a, 0)) {
        TypeId place = add_type(s, "bench.Placement", 96, Storage::Table), pos = add_type(s, "bench.Pos", 16, Storage::Table);
        sel = add_type(s, "bench.Selected", 4, Storage::Sparse);
        TypeId key[2] = {std::min(place, pos), std::max(place, pos)};
        table = s->table_for(key, 2);
    }

    uint64_t random() {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return rng * 2685821657736338717ull;
    }

    // Each step creates `step` elements in a 112-byte table; every other one also joins a sparse pool.
    std::vector<double> grow(uint32_t n, uint32_t step) {
        std::vector<double> ms;
        uint32_t v = 1;
        live.reserve(n);
        while (live.size() < n) {
            Timer t;
            for (uint32_t j = 0; j < step && live.size() < n; ++j) {
                Id id(0, next++);
                s->create_in_with_id(id, table);
                if (id.counter() % 2) s->add(id, sel, &v);
                live.push_back(id);
            }
            end_step(s);
            ms.push_back(t.ms());
        }
        return ms;
    }

    // Deletes everything in random order, `step` a step.
    std::vector<double> clear(uint32_t step) {
        for (size_t i = live.size(); i > 1; --i) std::swap(live[i - 1], live[random() % i]);
        std::vector<double> ms;
        while (!live.empty()) {
            Timer t;
            for (uint32_t j = 0; j < step && !live.empty(); ++j) {
                s->destroy(live.back());
                live.pop_back();
            }
            end_step(s);
            ms.push_back(t.ms());
        }
        // The bench's own list of ids goes too, so resident memory from here on is the store's.
        std::vector<Id>().swap(live);
        return ms;
    }

    std::vector<double> idle(uint32_t steps) {
        std::vector<double> ms;
        for (uint32_t i = 0; i < steps; ++i) {
            Timer t;
            end_step(s);
            ms.push_back(t.ms());
        }
        return ms;
    }

    void report(const char* stage, const std::vector<double>& ms) {
        Resident r = resident();
        std::printf("%-30s worst step %7.2f ms, p99 %6.2f, median %6.3f | resident %8.1f MB, footprint %8.1f MB | heap %8.1f MB, ranges %8.1f MB\n",
                    stage, ms.empty() ? 0 : *std::max_element(ms.begin(), ms.end()), pct(ms, 0.99), pct(ms, 0.5), r.rss, r.footprint,
                    double(arena->heap_size()) / 1e6, double(arena->range_bytes()) / 1e6);
    }
};

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    uint32_t n = 10000000, step = 10000, quiet = 600;
    bool shared = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--shared") shared = true;
        else if (i + 1 < argc && a == "--n") n = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (i + 1 < argc && a == "--step") step = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (i + 1 < argc && a == "--quiet") quiet = uint32_t(std::strtoul(argv[++i], nullptr, 10));
    }
    Arena* arena = nullptr;
#if defined(__linux__)
    int fd = -1;
    if (shared) arena = Arena::create_shared(World::kDefaultReserve, reinterpret_cast<void*>(uintptr_t(0x7e0000000000)), &fd);
#endif
    if (!arena) arena = Arena::create_private(World::kDefaultReserve);
    std::printf("== a board of %u elements (112-byte rows, half of them in a sparse pool), %u changes a step, %s arena ==\n", n, step,
                shared ? "shared" : "private");
    Board b(arena);
    b.report("start", {});
    b.report("grown to the peak", b.grow(n, step));
    double heap = double(arena->heap_size()), ranges = double(arena->range_bytes());
    b.report("cleared", b.clear(step));
    b.report("idle steps after the clear", b.idle(quiet));
    b.report("grown again to the peak", b.grow(n, step));
    std::printf("address after growing again / at the first peak: heap %.3f, ranges %.3f\n", double(arena->heap_size()) / heap,
                double(arena->range_bytes()) / ranges);
    Arena::destroy(arena);
    return 0;
}
