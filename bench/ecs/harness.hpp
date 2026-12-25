#pragma once
// Shared board data, workloads, timing, spatial grid, serializer and thread pool; every contender runs this exact harness.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

struct Transform { float x, y, z, rot, sx, sy; };
struct Bounds { float minx, miny, maxx, maxy; };
struct StrokeRef { uint32_t stroke, style; };
struct Velocity { float vx, vy; };
struct Mass { float inv; };
struct Highlight { float r, g, b, a; };
struct Spin { float omega, phase; };
struct LocalT { Transform t; };
struct WorldT { Transform t; };
template <int N> struct Extra { float v; };
constexpr int kExtras = 10;

constexpr float kDt = 1.0f / 120.0f;
constexpr float kWorld = 1000.0f;
inline volatile float g_sink;

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 1) {}
    uint64_t next() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return s * 2685821657736338717ULL; }
    uint32_t below(uint32_t n) { return uint32_t(((next() >> 32) * uint64_t(n)) >> 32); }
    float unit() { return float(next() >> 40) / float(1u << 24); }
};

struct Config {
    std::string mode = "main", variant = "default";
    uint32_t n = 1000000, groups = 1000, frames = 500, warmup = 20, depth = 1, batch = 10000;
    double capSeconds = 180;
};

inline Config parseArgs(int argc, char** argv) {
    Config c;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i], v = argv[i + 1];
        if (k == "--mode") c.mode = v;
        else if (k == "--variant") c.variant = v;
        else if (k == "--n") c.n = uint32_t(std::stoul(v));
        else if (k == "--frames") c.frames = uint32_t(std::stoul(v));
        else if (k == "--depth") c.depth = uint32_t(std::stoul(v));
        else if (k == "--cap") c.capSeconds = std::stod(v);
    }
    c.batch = std::min(c.batch, c.n);
    return c;
}

inline Transform makeTransform(Rng& r) { return {r.unit() * kWorld, r.unit() * kWorld, 0, 0, 1 + r.unit(), 1 + r.unit()}; }

inline void updateBounds(const Transform& t, Bounds& b) {
    b.minx = t.x - 0.5f * t.sx; b.miny = t.y - 0.5f * t.sy;
    b.maxx = t.x + 0.5f * t.sx; b.maxy = t.y + 0.5f * t.sy;
}

inline void moveStep(Transform& t) {
    t.x += 0.5f; if (t.x >= kWorld) t.x -= kWorld;
    t.y += 0.25f; if (t.y >= kWorld) t.y -= kWorld;
}

inline void compose(const Transform& p, const Transform& l, Transform& w) {
    w.x = p.x + l.x * p.sx; w.y = p.y + l.y * p.sy; w.z = p.z + l.z;
    w.rot = p.rot + l.rot; w.sx = p.sx * l.sx; w.sy = p.sy * l.sy;
}

inline void spinStep(std::byte* p) {
    Spin s;
    std::memcpy(&s, p, sizeof s);
    s.phase += s.omega * kDt;
    std::memcpy(p, &s, sizeof s);
}

// The board every contender loads: 1% dynamic, 1% with mass (half overlapping), random group parents.
struct Board {
    static constexpr uint8_t kVel = 1, kMass = 2;
    uint32_t n = 0, groups = 0, velEvery = 1;
    bool explode = false;
    std::vector<Transform> tr;
    std::vector<uint32_t> parent;
    std::vector<uint8_t> flags;
    std::vector<uint16_t> combo;
    std::vector<uint32_t> dynamicIds;
};

inline Board makeBoard(uint32_t n, uint32_t groups, bool explode) {
    Board b;
    b.n = n; b.groups = groups; b.explode = explode;
    b.velEvery = std::max(1u, n / 10000);
    uint32_t ve = b.velEvery;
    b.tr.resize(n); b.parent.resize(n); b.flags.resize(n); b.combo.resize(n);
    Rng r(42);
    for (uint32_t i = 0; i < n; ++i) {
        b.tr[i] = makeTransform(r);
        b.parent[i] = r.below(groups);
        uint8_t f = 0;
        if (i % ve == 0) { f |= Board::kVel; b.dynamicIds.push_back(i); }
        if (ve > 1 && (i % (2 * ve) == 0 || i % (2 * ve) == ve / 2)) f |= Board::kMass;
        b.flags[i] = f;
        b.combo[i] = explode ? uint16_t(i % 1000) : 0;
    }
    return b;
}

// Forest of ~n nodes, each tree has the requested depth; nodes are in BFS order so parents precede children.
struct Tree {
    uint32_t n = 0;
    std::vector<int32_t> parent;
    std::vector<uint8_t> depth;
    std::vector<Transform> local;
};

inline Tree makeTree(uint32_t target, uint32_t d) {
    uint32_t branch = d == 1 ? 999 : uint32_t(std::max(2.0, std::round(std::pow(1000.0, 1.0 / d))));
    Tree t;
    Rng r(17);
    auto add = [&](int32_t p, uint8_t dep) {
        t.parent.push_back(p); t.depth.push_back(dep);
        t.local.push_back({r.unit() * 10, r.unit() * 10, 0, r.unit(), 0.9f + 0.2f * r.unit(), 0.9f + 0.2f * r.unit()});
        return int32_t(t.parent.size() - 1);
    };
    while (t.parent.size() < target) {
        std::vector<int32_t> level{add(-1, 0)};
        for (uint32_t dep = 1; dep <= d && t.parent.size() < target; ++dep) {
            std::vector<int32_t> next;
            for (int32_t p : level)
                for (uint32_t b = 0; b < branch && t.parent.size() < target; ++b) next.push_back(add(p, uint8_t(dep)));
            level.swap(next);
        }
    }
    t.n = uint32_t(t.parent.size());
    return t;
}

// The one spatial index every contender feeds: uniform grid over the board.
struct Grid {
    static constexpr int kDim = 100;
    static constexpr float kCell = kWorld / kDim;
    std::vector<std::vector<uint32_t>> cells;
    std::vector<uint32_t> cellOf, posInCell;
    // By value: std::clamp works on addresses, and g++ puts the numbers in memory for it.
    static int line(float v) {
        int c = int(v / kCell);
        return c < 0 ? 0 : c >= kDim ? kDim - 1 : c;
    }
    static int cellIndex(float x, float y) { return line(y) * kDim + line(x); }
    void init(const std::vector<Transform>& tr) {
        cells.assign(kDim * kDim, {});
        cellOf.resize(tr.size()); posInCell.resize(tr.size());
        for (uint32_t i = 0; i < tr.size(); ++i) insert(i, cellIndex(tr[i].x, tr[i].y));
    }
    void insert(uint32_t id, int c) { cellOf[id] = uint32_t(c); posInCell[id] = uint32_t(cells[c].size()); cells[c].push_back(id); }
    void move(uint32_t id, float x, float y) {
        int c = cellIndex(x, y);
        if (uint32_t(c) == cellOf[id]) return;
        // Its place is read once: C++ would read it again after a write, which may have changed it.
        const uint32_t at = posInCell[id];
        auto& old = cells[cellOf[id]];
        uint32_t last = old.back();
        old[at] = last; posInCell[last] = at; old.pop_back();
        insert(id, c);
    }
    void query(float x0, float y0, float x1, float y1, std::vector<uint32_t>& out) const {
        out.clear();
        int cx0 = line(x0), cx1 = line(x1), cy0 = line(y0), cy1 = line(y1);
        for (int cy = cy0; cy <= cy1; ++cy)
            for (int cx = cx0; cx <= cx1; ++cx) {
                const auto& c = cells[cy * kDim + cx];
                out.insert(out.end(), c.begin(), c.end());
            }
    }
};

// Byte buffer for replication deltas and snapshots; identical serializer for everyone.
struct Bytes {
    std::unique_ptr<uint8_t[]> data;
    size_t size = 0, cap = 0;
    void clear() { size = 0; }
    void reserve(size_t c) {
        if (c <= cap) return;
        auto nd = std::make_unique<uint8_t[]>(c);
        if (size) std::memcpy(nd.get(), data.get(), size);
        data = std::move(nd); cap = c;
    }
    // Room for a whole record is taken once. Field by field, C++ reads the buffer's address and size again after each, since a byte
    // written may have changed them; Rust knows it hasn't.
    uint8_t* room(size_t n) {
        if (size + n > cap) reserve(std::max(cap * 2, size + n + 4096));
        size += n;
        return data.get() + size - n;
    }
    void putDelta(uint32_t id, const Transform& t) {
        uint8_t* p = room(28);
        std::memcpy(p, &id, 4);
        std::memcpy(p + 4, &t, 24);
    }
    void putSnap(uint32_t id, const Transform& t, const Bounds& b, const StrokeRef& s) {
        uint8_t* p = room(52);
        std::memcpy(p, &id, 4);
        std::memcpy(p + 4, &t, 24);
        std::memcpy(p + 28, &b, 16);
        std::memcpy(p + 44, &s, 8);
    }
};

// Persistent fork-join pool for contenders without their own threading.
struct ThreadPool {
    std::vector<std::thread> workers;
    std::atomic<uint64_t> epoch{0};
    std::atomic<int> pending{0};
    std::atomic<bool> quit{false};
    std::function<void(int, int)> job;
    int active = 1;
    explicit ThreadPool(int maxThreads) {
        for (int i = 1; i < maxThreads; ++i) workers.emplace_back([this, i] { loop(i); });
    }
    void loop(int idx) {
        uint64_t seen = 0;
        for (;;) {
            epoch.wait(seen);
            seen = epoch.load();
            if (quit) return;
            if (idx < active) {
                job(idx, active);
                if (pending.fetch_sub(1) == 1) pending.notify_one();
            }
        }
    }
    void run(int threads, const std::function<void(int, int)>& fn) {
        if (threads <= 1) { fn(0, 1); return; }
        job = fn; active = threads; pending = threads - 1;
        epoch.fetch_add(1); epoch.notify_all();
        fn(0, threads);
        int p;
        while ((p = pending.load()) != 0) pending.wait(p);
    }
    ~ThreadPool() { quit = true; epoch.fetch_add(1); epoch.notify_all(); for (auto& t : workers) t.join(); }
};

inline std::pair<size_t, size_t> splitRange(size_t n, int i, int k) { return {n * size_t(i) / size_t(k), n * size_t(i + 1) / size_t(k)}; }

inline size_t rssBytes() {
    long pages = 0, rss = 0;
    std::ifstream f("/proc/self/statm");
    f >> pages >> rss;
    return size_t(rss) * size_t(sysconf(_SC_PAGESIZE));
}

inline double peakRssMb() { rusage u{}; getrusage(RUSAGE_SELF, &u); return double(u.ru_maxrss) / 1024.0; }

using Clock = std::chrono::steady_clock;
struct Timer {
    Clock::time_point t0 = Clock::now();
    double us() const { return std::chrono::duration<double, std::micro>(Clock::now() - t0).count(); }
};

struct Stats {
    std::string who;
    std::vector<std::pair<std::string, std::vector<double>>> rows;
    std::vector<std::pair<std::string, double>> scalars;
    std::vector<double>& get(const std::string& k) {
        for (auto& r : rows) if (r.first == k) return r.second;
        rows.emplace_back(k, std::vector<double>{});
        return rows.back().second;
    }
    void add(const std::string& k, double v) { get(k).push_back(v); }
    void scalar(const std::string& k, double v) { scalars.emplace_back(k, v); std::printf("SCALAR %s %s %.3f\n", who.c_str(), k.c_str(), v); std::fflush(stdout); }
    void print() {
        for (auto& [k, v] : rows) {
            if (v.empty()) continue;
            std::sort(v.begin(), v.end());
            double p50 = v[v.size() / 2], p99 = v[std::min(v.size() - 1, v.size() * 99 / 100)];
            std::printf("RESULT %s %s p50_us=%.2f p99_us=%.2f n=%zu\n", who.c_str(), k.c_str(), p50, p99, v.size());
        }
        std::fflush(stdout);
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

template <class S> int runMain(const Config& cfg, S& s, Stats& st) {
    Board board = makeBoard(cfg.n, cfg.groups, false);
    size_t rss0 = rssBytes();
    { Timer t; s.build(board); st.scalar("e2_bulk_load_ms", t.us() / 1000); }
    st.scalar("o_bytes_per_element", double(rssBytes() - rss0) / double(cfg.n));
    Grid grid;
    grid.init(board.tr);

    Sampler sampler(cfg.n, 7);
    Rng rng(99);
    const uint32_t k = cfg.batch;
    std::vector<uint32_t> pick(k), groupPick(k), readIds(100000), viewIds, evTargets(k);
    std::vector<float> evImpulse(k);
    Bytes bytes;
    bytes.reserve(size_t(k) * 32);
    auto take = [&] { const uint32_t* p = sampler.take(k); std::copy(p, p + k, pick.begin()); };

    Timer cap;
    uint32_t done = 0;
    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        bool rec = f >= cfg.warmup;
        { Timer t; s.sysVelocity(); if (rec) st.add("a_velocity_10k_of_1M", t.us()); }
        { Timer t; s.passAll(); if (rec) st.add("b_full_pass_1M", t.us()); }
        if constexpr (requires { s.extraPerFrame(st, rec); }) s.extraPerFrame(st, rec);
        { Timer t; s.query3(); if (rec) st.add("c_query_T_V_M", t.us()); }
        take();
        { Timer t; s.attachDetach(pick.data(), k); if (rec) st.add("d_attach_detach_10k", t.us()); }
        { uint32_t id = rng.below(cfg.n); Timer t; s.attachOne(id); double us = t.us(); s.detachOne(id); if (rec) st.add("d_single_attach", us); }
        { Timer t; s.createDestroy(k, rng); if (rec) st.add("e_create_destroy_10k", t.us()); }
        {
            uint32_t ps[100];
            for (auto& p : ps) p = rng.below(cfg.groups);
            Timer t;
            float sum = 0;
            for (uint32_t p : ps) sum += s.childrenSum(p);
            g_sink = sum;
            if (rec) st.add("f_children_per_parent", t.us() / 100);
        }
        take();
        for (auto& g : groupPick) g = rng.below(cfg.groups);
        { Timer t; s.reparent(pick.data(), groupPick.data(), k); if (rec) st.add("f_reparent_10k", t.us()); }
        for (auto& id : readIds) id = rng.below(cfg.n);
        { Timer t; g_sink = s.randomRead(readIds.data(), uint32_t(readIds.size())); if (rec) st.add("g_random_read_100k", t.us()); }
        take();
        { Timer t; s.moveFeed(pick.data(), k, grid); if (rec) st.add("h_move_feed_10k", t.us()); }
        {
            float x = rng.unit() * (kWorld - 100), y = rng.unit() * (kWorld - 100);
            grid.query(x, y, x + 100, y + 100, viewIds);
            Timer t; g_sink = s.randomRead(viewIds.data(), uint32_t(viewIds.size()));
            if (rec) st.add("h_viewport_read", t.us());
        }
        take();
        { Timer t; s.trackedWrite(pick.data(), k); bytes.clear(); s.collectDelta(bytes); if (rec) st.add("i_delta_10k_to_bytes", t.us()); }
        for (uint32_t i = 0; i < k; ++i) { evTargets[i] = board.dynamicIds[rng.below(uint32_t(board.dynamicIds.size()))]; evImpulse[i] = rng.unit(); }
        if constexpr (!requires { S::kNoEvents; }) { Timer t; s.emitEvents(evTargets.data(), evImpulse.data(), k); if (rec) st.add("k_events_10k", t.us()); }
        done = f + 1;
        if (cap.us() > cfg.capSeconds * 1e6) break;
    }
    st.scalar("frames_done", double(done > cfg.warmup ? done - cfg.warmup : 0));
    st.scalar("delta_bytes", double(bytes.size));

    // Grid-only reference costs: subtract from h_* to isolate the store's share.
    for (int r = 0; r < 200; ++r) {
        take();
        std::vector<float> xs(k), ys(k);
        for (uint32_t i = 0; i < k; ++i) { xs[i] = rng.unit() * kWorld; ys[i] = rng.unit() * kWorld; }
        Timer t;
        for (uint32_t i = 0; i < k; ++i) grid.move(pick[i], xs[i], ys[i]);
        st.add("h_ref_grid_move_only_10k", t.us());
        float x = rng.unit() * (kWorld - 100), y = rng.unit() * (kWorld - 100);
        Timer t2; grid.query(x, y, x + 100, y + 100, viewIds); st.add("h_ref_grid_query_only", t2.us());
    }

    bytes.reserve(size_t(cfg.n) * 56);
    for (int r = 0; r < 20; ++r) { bytes.clear(); Timer t; s.snapshot(bytes); st.add("i_snapshot_1M_to_bytes", t.us()); }
    st.scalar("snapshot_bytes", double(bytes.size));

    { Timer t; s.rtRegister(); st.scalar("j_runtime_register_us", t.us()); }
    take();
    { Timer t; s.rtAttach(pick.data(), k); st.scalar("j_runtime_attach_10k_us", t.us()); }
    { Timer t; s.ctRegister(); st.scalar("j_compiletime_register_us", t.us()); }
    { Timer t; s.ctAttach(pick.data(), k); st.scalar("j_compiletime_attach_10k_us", t.us()); }
    for (uint32_t f = 0; f < cfg.frames; ++f) {
        { Timer t; s.rtIter(); st.add("j_runtime_iter_10k", t.us()); }
        { Timer t; s.ctIter(); st.add("j_compiletime_iter_10k", t.us()); }
    }
    st.scalar("o_peak_rss_mb", peakRssMb());
    return 0;
}

template <class S> int runTree(const Config& cfg, S& s, Stats& st) {
    Tree tree = makeTree(cfg.n, cfg.depth);
    st.scalar("tree_nodes", tree.n);
    { Timer t; s.buildTree(tree); st.scalar("f_tree_build_ms", t.us() / 1000); }
    Timer cap;
    uint32_t done = 0;
    std::string key = "f_propagate_depth_" + std::to_string(cfg.depth);
    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        Timer t; s.propagate();
        if (f >= cfg.warmup) st.add(key, t.us());
        done = f + 1;
        if (cap.us() > cfg.capSeconds * 1e6) break;
    }
    std::vector<Transform> ref(tree.n);
    for (uint32_t i = 0; i < tree.n; ++i) {
        if (tree.parent[i] < 0) ref[i] = tree.local[i];
        else compose(ref[tree.parent[i]], tree.local[i], ref[i]);
    }
    Rng r(5);
    uint32_t bad = 0;
    for (int i = 0; i < 1000; ++i) {
        uint32_t id = r.below(tree.n);
        if (std::fabs(s.worldX(id) - ref[id].x) > 1e-2f * (1 + std::fabs(ref[id].x))) ++bad;
    }
    st.scalar("f_propagate_mismatches_of_1000", bad);
    st.scalar("frames_done", double(done > cfg.warmup ? done - cfg.warmup : 0));
    st.scalar("o_peak_rss_mb", peakRssMb());
    return 0;
}

template <class S> int runExplode(const Config& cfg, S& s, Stats& st) {
    Board board = makeBoard(cfg.n, cfg.groups, true);
    size_t rss0 = rssBytes();
    { Timer t; s.build(board); st.scalar("l_bulk_load_ms", t.us() / 1000); }
    st.scalar("l_bytes_per_element", double(rssBytes() - rss0) / double(cfg.n));
    Sampler sampler(cfg.n, 7);
    Rng rng(99);
    const uint32_t k = cfg.batch;
    Timer cap;
    uint32_t done = 0;
    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        bool rec = f >= cfg.warmup;
        { Timer t; s.sysVelocity(); if (rec) st.add("l_a_velocity", t.us()); }
        { Timer t; s.passAll(); if (rec) st.add("l_b_full_pass", t.us()); }
        { Timer t; s.query3(); if (rec) st.add("l_c_query_T_V_M", t.us()); }
        const uint32_t* p = sampler.take(k);
        { Timer t; s.attachDetach(p, k); if (rec) st.add("l_d_attach_detach_10k", t.us()); }
        { uint32_t id = rng.below(cfg.n); Timer t; s.attachOne(id); double us = t.us(); s.detachOne(id); if (rec) st.add("l_d_single_attach", us); }
        done = f + 1;
        if (cap.us() > cfg.capSeconds * 1e6) break;
    }
    st.scalar("frames_done", double(done > cfg.warmup ? done - cfg.warmup : 0));
    st.scalar("o_peak_rss_mb", peakRssMb());
    return 0;
}

template <class S> int runScale(const Config& cfg, S& s, Stats& st) {
    Board board = makeBoard(cfg.n, cfg.groups, false);
    size_t rss0 = rssBytes();
    { Timer t; s.build(board); st.scalar("n_bulk_load_ms", t.us() / 1000); }
    st.scalar("n_bytes_per_element", double(rssBytes() - rss0) / double(cfg.n));
    st.scalar("n_dynamic", double(board.dynamicIds.size()));
    Timer cap;
    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        bool rec = f >= cfg.warmup;
        { Timer t; s.sysVelocity(); if (rec) st.add("n_a_velocity_n" + std::to_string(cfg.n), t.us()); }
        { Timer t; s.passAll(); if (rec) st.add("n_b_full_pass_n" + std::to_string(cfg.n), t.us()); }
        if (cap.us() > cfg.capSeconds * 1e6) break;
    }
    st.scalar("o_peak_rss_mb", peakRssMb());
    return 0;
}

template <class S> int runMt(const Config& cfg, S& s, Stats& st) {
    Board board = makeBoard(cfg.n, cfg.groups, false);
    s.build(board);
    ThreadPool pool(16);
    for (int threads : {1, 4, 8, 16}) {
        std::string key = "m_full_pass_threads_" + std::to_string(threads);
        for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
            Timer t; s.passAllParallel(pool, threads);
            if (f >= cfg.warmup) st.add(key, t.us());
        }
    }
    return 0;
}

template <class S> int runBench(int argc, char** argv) {
    Config cfg = parseArgs(argc, argv);
    Stats st;
    S s(cfg);
    st.who = s.name();
    int rc = 0;
    if (cfg.mode == "main") rc = runMain(cfg, s, st);
    else if (cfg.mode == "tree") rc = runTree(cfg, s, st);
    else if (cfg.mode == "explode") rc = runExplode(cfg, s, st);
    else if (cfg.mode == "scale") rc = runScale(cfg, s, st);
    else if (cfg.mode == "mt") rc = runMt(cfg, s, st);
    std::string info = s.info();
    if (!info.empty()) std::printf("INFO %s %s\n", st.who.c_str(), info.c_str());
    st.print();
    return rc;
}

// Calls f(std::integral_constant<int, N>) for every bit N set in combo.
template <class F, int... Ns> void forEachExtraImpl(uint16_t combo, F&& f, std::integer_sequence<int, Ns...>) {
    ((combo & (1u << Ns) ? f(std::integral_constant<int, Ns>{}) : void()), ...);
}
template <class F> void forEachExtra(uint16_t combo, F&& f) { forEachExtraImpl(combo, f, std::make_integer_sequence<int, kExtras>{}); }
