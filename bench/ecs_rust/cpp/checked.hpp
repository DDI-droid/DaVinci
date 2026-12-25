#pragma once
// Prints the checks src/harness.rs prints, for a C++ contender, after everything is timed.
// runBench calls info() last, so the shared harness and the adapters stay as they are.
// A contender derives from its adapter and adds: transform, bounds, velocity, highlighted, spin and eachChild.
#include "harness.hpp"

#include <optional>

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
        if (cfg.mode == "tree") {
            Fold worlds;
            for (uint32_t i = 0, n = makeTree(cfg.n, cfg.depth).n; i < n; ++i) worlds.add(i, this->worldX(i));
            print("tree", worlds);
        }
        return Base::info();
    }

private:
    void print(const char* key, const std::string& value) { std::printf("CHECK %s %s %s\n", this->name().c_str(), key, value.c_str()); }
    void print(const char* key, const Fold& f) {
        char text[64];
        std::snprintf(text, sizeof text, "%llu:%016llx", (unsigned long long)f.count, (unsigned long long)f.hash);
        print(key, std::string(text));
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
