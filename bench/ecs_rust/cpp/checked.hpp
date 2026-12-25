#pragma once
// Prints the checks src/harness.rs prints, for a C++ contender, after everything is timed.
// runBench calls info() last, so the shared harness and the adapters stay as they are.
// A contender derives from its adapter and adds: transform, bounds, velocity, highlighted, spin and eachChild.
#include "harness.hpp"

#include <optional>

#ifdef __APPLE__
#include <mach/mach.h>
// The shared harness reads memory from /proc, which a Mac hasn't got.
inline double residentBytes() {
    mach_task_basic_info info{};
    mach_msg_type_number_t words = MACH_TASK_BASIC_INFO_COUNT;
    task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &words);
    return double(info.resident_size);
}
#endif

struct Fold {
    uint64_t count = 0, hash = 0;
    static uint64_t mix(uint64_t h) {
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        h *= 0x94d049bb133111ebull;
        return h ^ (h >> 31);
    }
    void addBytes(uint32_t id, const uint8_t* p, size_t size) {
        uint64_t h = mix(uint64_t(id) + 1);
        for (size_t i = 0; i + 4 <= size; i += 4) {
            uint32_t word;
            std::memcpy(&word, p + i, 4);
            h = mix(h ^ word);
        }
        ++count;
        hash += h;
    }
    template <class T> void add(uint32_t id, const T& v) { addBytes(id, reinterpret_cast<const uint8_t*>(&v), sizeof v); }
    static Fold records(const Bytes& b, size_t size) {
        Fold f;
        for (size_t at = 0; at + size <= b.size; at += size) {
            uint32_t id;
            std::memcpy(&id, b.data.get() + at, 4);
            f.addBytes(id, b.data.get() + at + 4, size - 4);
        }
        return f;
    }
};

template <class Base> struct Checked : Base {
    using Base::Base;

#ifdef __APPLE__
    double loadedBytes = 0;
    void build(const Board& b) {
        double before = residentBytes();
        Base::build(b);
        loadedBytes = residentBytes() - before;
    }
#endif

    // Every contender runs the velocity and bounds passes twice a frame, so all end in the same state.
    void extraPerFrame(Stats& st, bool rec) {
        if constexpr (Base::kOwnQueries) Base::extraPerFrame(st, rec);
        else {
            this->sysVelocity();
            this->passAll();
        }
    }

    std::string info() {
        const Config& cfg = this->cfg;
        if (cfg.mode == "main") checkMain(cfg);
        if (cfg.mode == "scale") checkPositions(cfg);
        if (cfg.mode == "tree") checkTree(cfg);
#ifdef __APPLE__
        if (cfg.mode == "main") scalar("o_bytes_per_element", loadedBytes / cfg.n);
        if (cfg.mode == "scale") scalar("n_bytes_per_element", loadedBytes / cfg.n);
#endif
        return Base::info();
    }

private:
    void print(const char* key, const std::string& value) { std::printf("CHECK %s %s %s\n", this->name().c_str(), key, value.c_str()); }
    void print(const char* key, const Fold& f) {
        char text[64];
        std::snprintf(text, sizeof text, "%llu:%016llx", (unsigned long long)f.count, (unsigned long long)f.hash);
        print(key, std::string(text));
    }

    void scalar(const char* key, double value) { std::printf("SCALAR %s %s %.3f\n", this->name().c_str(), key, value); }

    // A compiler may round p + l * s once (fused) or twice, so x counts as equal within 1/100,000 of the widest one.
    void checkTree(const Config& cfg) {
        Tree tree = makeTree(cfg.n, cfg.depth);
        std::vector<Transform> once = tree.local, twice = tree.local;
        float widest = 0;
        for (uint32_t i = 0; i < tree.n; ++i) {
            if (tree.parent[i] >= 0) {
                const Transform &local = tree.local[i], &p1 = once[size_t(tree.parent[i])], &p2 = twice[size_t(tree.parent[i])];
                once[i].x = std::fma(local.x, p1.sx, p1.x);
                volatile float product = local.x * p2.sx;
                twice[i].x = p2.x + product;
                once[i].sx = twice[i].sx = p1.sx * local.sx;
            }
            widest = std::max(widest, std::fabs(once[i].x));
        }
        Fold worlds;
        uint32_t roundedOnce = 0, roundedTwice = 0;
        for (uint32_t i = 0; i < tree.n; ++i) {
            float x = this->worldX(i);
            roundedOnce += x == once[i].x;
            roundedTwice += x == twice[i].x;
            worlds.add(i, std::fabs(x - once[i].x) <= widest * 1e-5f ? once[i].x : x);
        }
        print("tree", worlds);
        scalar("tree_nodes_as_if_rounded_once", roundedOnce);
        scalar("tree_nodes_as_if_rounded_twice", roundedTwice);
    }

    void checkPositions(const Config& cfg) {
        Fold positions, bounds;
        for (uint32_t i = 0; i < cfg.n; ++i) {
            positions.add(i, this->transform(i));
            bounds.add(i, this->bounds(i));
        }
        print("positions", positions);
        print("bounds", bounds);
    }

    void checkMain(const Config& cfg) {
        Bytes bytes;
        this->snapshot(bytes);
        print("snapshot", Fold::records(bytes, 52));
        checkPositions(cfg);

        Fold velocities;
        for (uint32_t i = 0; i < cfg.n; ++i)
            if (std::optional<Velocity> v = this->velocity(i)) velocities.add(i, *v);
        print("velocities", velocities);

        Fold children;
        for (uint32_t g = 0; g < cfg.groups; ++g)
            this->eachChild(g, [&](uint32_t c) {
                if (c >= cfg.groups) children.add(c, g);
            });
        print("children", children);

        for (bool runtime : {false, true}) {
            Fold spins;
            for (uint32_t i = 0; i < cfg.n; ++i)
                if (std::optional<Spin> s = this->spin(i, runtime)) spins.add(i, *s);
            print(runtime ? "runtime_spins" : "compiled_spins", spins);
        }

        Rng r(11);
        std::vector<uint32_t> ids(100000);
        for (uint32_t& id : ids) id = r.below(cfg.n);
        float sum = this->randomRead(ids.data(), uint32_t(ids.size()));
        uint32_t bits;
        std::memcpy(&bits, &sum, 4);
        char text[16];
        std::snprintf(text, sizeof text, "%08x", bits);
        print("reads", std::string(text));

        Sampler sampler(cfg.n, 13);
        auto take = [&](uint32_t k) { const uint32_t* p = sampler.take(k); return std::vector<uint32_t>(p, p + k); };
        std::vector<uint32_t> few = take(100);
        auto count = [&] { return std::to_string(std::count_if(few.begin(), few.end(), [&](uint32_t i) { return this->highlighted(i); })); };
        for (uint32_t i : few) this->attachOne(i);
        std::string on = count();
        for (uint32_t i : few) this->detachOne(i);
        print("highlights", on + ":" + count());

        std::vector<uint32_t> batch = take(cfg.batch);
        this->trackedWrite(batch.data(), cfg.batch);
        bytes.clear();
        this->collectDelta(bytes);
        print("delta", Fold::records(bytes, 28));

        std::vector<Transform> positions(cfg.n);
        for (uint32_t i = 0; i < cfg.n; ++i) positions[i] = this->transform(i);
        Grid grid;
        grid.init(positions);
        batch = take(cfg.batch);
        this->moveFeed(batch.data(), cfg.batch, grid);
        Fold cells;
        for (uint32_t i = 0; i < cfg.n; ++i) cells.add(i, grid.cellOf[i]);
        print("grid", cells);
    }
};
