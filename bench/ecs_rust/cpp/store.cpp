// DaVinci's store with bench/ecs/store_adapter.hpp as it is, plus the checks.
#ifdef OLD_CALLS
#include "old_calls.hpp"
using Calls = OldCalls;
#else
#include "store_adapter.hpp"
using Calls = V1Store;
#endif

#include "checked.hpp"

struct ById : Calls {
    using Calls::Calls;
    static constexpr bool kOwnQueries = true;

    Transform transform(uint32_t i) { return *at<Transform>(id(i), cT); }
    Bounds bounds(uint32_t i) { return *at<Bounds>(id(i), cB); }
    std::optional<Velocity> velocity(uint32_t i) {
        const Velocity* v = at<Velocity>(id(i), cV);
        return v ? std::optional(*v) : std::nullopt;
    }
    bool highlighted(uint32_t i) { return at<Highlight>(id(i), cHL) != nullptr; }
    std::optional<Spin> spin(uint32_t i, bool runtime) {
        const Spin* v = at<Spin>(id(i), runtime ? cRSpin : cSpin);
        return v ? std::optional(*v) : std::nullopt;
    }
    template <class F> void eachChild(uint32_t g, F&& f) {
        for (Id c : s->kids(id(g))) f(idx(c));
    }
    std::string info() const {
        printPages();
        return Calls::info();
    }
#ifdef COLLAPSE
    void build(const Board& b) {
        Calls::build(b);
        gatherPages();
    }
    void buildTree(const Tree& t) {
        Calls::buildTree(t);
        gatherPages();
    }
#endif

private:
#ifdef COLLAPSE
    // Asks for a huge page wherever one is begun; the kernel does it on request, whatever its setting for shared memory.
    void gatherPages() const {
        const size_t huge = size_t(2) << 20, page = size_t(sysconf(_SC_PAGESIZE));
        auto* base = reinterpret_cast<std::byte*>(s->arena);
        std::vector<std::byte*> begun;
        Timer find;
        for (size_t at = 0; at < s->arena->reserved(); at += huge) {
            unsigned char present = 0;
            if (mincore(base + at, page, &present) == 0 && (present & 1)) begun.push_back(base + at);
        }
        std::printf("SCALAR %s collapse_find_ms %.2f\n", name().c_str(), find.us() / 1000);
        Timer gather;
        for (std::byte* p : begun) madvise(p, huge, MADV_COLLAPSE);
        std::printf("SCALAR %s collapse_gather_ms %.2f\n", name().c_str(), gather.us() / 1000);
    }
#endif
    // How much of the arena is in memory, and how much of that in huge pages; only Linux tells.
    void printPages() const {
        const uintptr_t from = uintptr_t(s->arena), to = from + s->arena->reserved();
        std::ifstream smaps("/proc/self/smaps");
        double resident = 0, huge = 0;
        bool inside = false;
        for (std::string line; std::getline(smaps, line);) {
            unsigned long long low = 0, high = 0, kb = 0;
            if (std::sscanf(line.c_str(), "%llx-%llx ", &low, &high) == 2) inside = low >= from && high <= to;
            else if (inside && std::sscanf(line.c_str(), "Rss: %llu", &kb) == 1) resident += double(kb) / 1024;
            else if (inside && (std::sscanf(line.c_str(), "AnonHugePages: %llu", &kb) == 1 || std::sscanf(line.c_str(), "ShmemPmdMapped: %llu", &kb) == 1))
                huge += double(kb) / 1024;
        }
        std::printf("SCALAR %s arena_resident_mb %.1f\nSCALAR %s arena_huge_pages_mb %.1f\n", name().c_str(), resident, name().c_str(), huge);
    }
};

int main(int argc, char** argv) { return runBench<Checked<ById>>(argc, argv); }
