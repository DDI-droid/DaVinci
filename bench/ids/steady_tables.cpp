// Hash tables filled to N entries and emptied: the worst single change and resident memory, std::unordered_* against the steady tables.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "davinci/steady.hpp"

using namespace dv;
using Clock = std::chrono::steady_clock;

namespace {

// Distinct keys in a scattered order: splitmix64 is a bijection.
uint64_t key_at(uint64_t i) {
    uint64_t z = i + 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

// Linux: the resident set. Apple: the physical footprint, which iOS counts against an app's limit.
double resident_mb() {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, task_info_t(&info), &count);
    return double(info.phys_footprint) / 1e6;
#else
    long size = 0, pages = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &size, &pages) != 2) pages = 0;
        std::fclose(f);
    }
    return double(pages) * double(sysconf(_SC_PAGESIZE)) / 1e6;
#endif
}

// Times every change on its own, one clock read per change.
struct Phase {
    double worst_ms = 0, total_ms = 0;
    uint64_t ops = 0, over_100us = 0, over_1ms = 0;
    template <class F> void run(uint64_t n, F&& change) {
        Clock::time_point start = Clock::now(), prev = start;
        for (uint64_t i = 0; i < n; ++i) {
            change(i);
            Clock::time_point now = Clock::now();
            double ms = std::chrono::duration<double, std::milli>(now - prev).count();
            prev = now;
            worst_ms = std::max(worst_ms, ms);
            over_100us += ms > 0.1;
            over_1ms += ms > 1;
        }
        ops = n;
        total_ms = std::chrono::duration<double, std::milli>(prev - start).count();
    }
    void print(const char* name) const {
        std::printf(" | %s %5.1f ns, worst %8.3f ms, >0.1 ms %5llu, >1 ms %4llu", name, total_ms * 1e6 / double(std::max<uint64_t>(ops, 1)), worst_ms,
                    (unsigned long long)over_100us, (unsigned long long)over_1ms);
    }
};

// Fills to n, empties, then keeps changing one key for a while, so dropped tables and shrinks have changes to go back with.
template <class Add, class Remove> void measure(const std::string& kind, const std::string& impl, uint64_t n, Add add, Remove remove) {
    double base = resident_mb();
    Phase fill, empty, after;
    fill.run(n, add);
    double full = resident_mb() - base;
    empty.run(n, remove);
    double emptied = resident_mb() - base;
    after.run(std::max<uint64_t>(1000000, n / 8), [&](uint64_t i) {
        if (i % 2) remove(n);
        else add(n);
    });
    double settled = resident_mb() - base;
    std::printf("%-3s %-6s %3lluM", kind.c_str(), impl.c_str(), (unsigned long long)(n / 1000000));
    fill.print("insert");
    empty.print("erase");
    after.print("after");
    std::printf(" | resident MB full %7.0f, emptied %7.0f, after %7.0f\n", full, emptied, settled);
    std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv) {
    std::string kind = "set", impl = "steady";
    uint64_t n = 1000000;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--kind")) kind = argv[i + 1];
        else if (!std::strcmp(argv[i], "--impl")) impl = argv[i + 1];
        else if (!std::strcmp(argv[i], "--n")) n = std::strtoull(argv[i + 1], nullptr, 10);
    }
    if (kind == "set" && impl == "std") {
        std::unordered_set<uint64_t> t;
        measure(kind, impl, n, [&](uint64_t i) { t.insert(key_at(i)); }, [&](uint64_t i) { t.erase(key_at(i)); });
    } else if (kind == "set") {
        SteadySet<uint64_t> t;
        measure(kind, impl, n, [&](uint64_t i) { t.insert(key_at(i)); }, [&](uint64_t i) { t.erase(key_at(i)); });
    } else if (impl == "std") {
        std::unordered_map<uint64_t, uint64_t> t;
        measure(kind, impl, n, [&](uint64_t i) { t.try_emplace(key_at(i), i); }, [&](uint64_t i) { t.erase(key_at(i)); });
    } else {
        SteadyMap<uint64_t, uint64_t> t;
        measure(kind, impl, n, [&](uint64_t i) { t.try_emplace(key_at(i), i); }, [&](uint64_t i) { t.erase(key_at(i)); });
    }
    return 0;
}
