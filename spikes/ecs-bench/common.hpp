#pragma once
// Shared types, workload sizes, timing and stats for every contender.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <numeric>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

struct Transform { float x, y, z, rot, sx, sy; };
struct Bounds { float minx, miny, maxx, maxy; };
struct StrokeRef { uint32_t stroke, style; };
struct Velocity { float vx, vy; };
struct Highlight { float r, g, b, a; };
struct Spin { float omega, phase; };

constexpr float kDt = 1.0f / 120.0f;

inline volatile float g_sink;

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 1) {}
    uint64_t next() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return s * 2685821657736338717ULL; }
    uint32_t below(uint32_t n) { return uint32_t(((next() >> 32) * uint64_t(n)) >> 32); }
    float unit() { return float(next() >> 40) / float(1u << 24); }
};

struct Config {
    uint32_t n = 1000000, groups = 1000, frames = 500, warmup = 20;
    uint32_t batch = 10000, parentsPerFrame = 100;
    uint32_t velEvery = 100, spinEvery = 1000;
    bool allSpin = false;
    std::string variant = "default";
};

inline Config parseArgs(int argc, char** argv) {
    Config c;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i], v = argv[i + 1];
        if (k == "--n") c.n = uint32_t(std::stoul(v));
        else if (k == "--groups") c.groups = uint32_t(std::stoul(v));
        else if (k == "--frames") c.frames = uint32_t(std::stoul(v));
        else if (k == "--velEvery") c.velEvery = uint32_t(std::stoul(v));
        else if (k == "--allSpin") c.allSpin = v == "1";
        else if (k == "--variant") c.variant = v;
    }
    if (c.batch > c.n) c.batch = c.n;
    return c;
}

inline bool hasVel(const Config& c, uint32_t i) { return i % c.velEvery == 0; }
inline bool hasSpin(const Config& c, uint32_t i) { return c.allSpin || i % c.spinEvery == 7; }

inline size_t rssBytes() {
    long pages = 0, rss = 0;
    std::ifstream f("/proc/self/statm");
    f >> pages >> rss;
    return size_t(rss) * size_t(sysconf(_SC_PAGESIZE));
}

using Clock = std::chrono::steady_clock;
struct Timer {
    Clock::time_point t0 = Clock::now();
    double us() const { return std::chrono::duration<double, std::micro>(Clock::now() - t0).count(); }
};

struct Stats {
    std::vector<std::pair<std::string, std::vector<double>>> rows;
    std::vector<std::pair<std::string, double>> scalars;
    std::vector<double>& get(const std::string& k) {
        for (auto& r : rows) if (r.first == k) return r.second;
        rows.emplace_back(k, std::vector<double>{});
        return rows.back().second;
    }
    void add(const std::string& k, double v) { get(k).push_back(v); }
    void scalar(const std::string& k, double v) { scalars.emplace_back(k, v); }
    void print(const std::string& who) {
        for (auto& [k, v] : rows) {
            std::sort(v.begin(), v.end());
            double p50 = v[v.size() / 2], p99 = v[std::min(v.size() - 1, v.size() * 99 / 100)];
            std::printf("RESULT %s %s p50_us=%.2f p99_us=%.2f n=%zu\n", who.c_str(), k.c_str(), p50, p99, v.size());
        }
        for (auto& [k, v] : scalars) std::printf("SCALAR %s %s %.3f\n", who.c_str(), k.c_str(), v);
    }
};

// Distinct uniform sample of k ids from [0,n) via partial Fisher-Yates on a persistent permutation.
struct Sampler {
    std::vector<uint32_t> perm;
    Rng rng;
    Sampler(uint32_t n, uint64_t seed) : perm(n), rng(seed) { std::iota(perm.begin(), perm.end(), 0u); }
    const uint32_t* take(uint32_t k) {
        uint32_t n = uint32_t(perm.size());
        for (uint32_t i = 0; i < k; ++i) std::swap(perm[i], perm[i + rng.below(n - i)]);
        return perm.data();
    }
};

inline Transform makeTransform(Rng& r) { return {r.unit() * 1000, r.unit() * 1000, 0, 0, 1 + r.unit(), 1 + r.unit()}; }

inline void updateBounds(const Transform& t, Bounds& b) {
    b.minx = t.x - 0.5f * t.sx; b.miny = t.y - 0.5f * t.sy;
    b.maxx = t.x + 0.5f * t.sx; b.maxy = t.y + 0.5f * t.sy;
}

inline void spinStep(std::byte* p) {
    Spin s;
    std::memcpy(&s, p, sizeof s);
    s.phase += s.omega * kDt;
    std::memcpy(p, &s, sizeof s);
}
