// spikes/ecs-bench/bench_soa.cpp at 9954272 as it was, without its main.
#pragma once
// Hand-written structure-of-arrays: dense arrays indexed by element id, side tables for optional data. Speed ceiling.

#include "harness.hpp"

#include <array>

template <class T>
struct Side {
    std::vector<T> data;
    std::vector<uint32_t> owner;
    std::vector<int32_t> slot;
    void ensure(size_t n) { if (slot.size() < n) slot.resize(n, -1); }
    void add(uint32_t e, const T& v) { slot[e] = int32_t(data.size()); data.push_back(v); owner.push_back(e); }
    void remove(uint32_t e) {
        int32_t s = slot[e];
        uint32_t last = owner.back();
        data[s] = data.back(); owner[s] = last; slot[last] = s;
        data.pop_back(); owner.pop_back(); slot[e] = -1;
    }
};

struct RtColumn {
    size_t size = 0;
    std::vector<std::byte> data;
    std::vector<uint32_t> owner;
};

struct Event { uint32_t target; float impulse; };

struct Store {
    const Config& cfg;
    std::vector<Transform> tr;
    std::vector<Bounds> bd;
    std::vector<StrokeRef> sr;
    std::vector<uint32_t> parent, idxInParent;
    std::vector<uint8_t> alive;
    std::vector<std::vector<uint32_t>> children;
    std::vector<uint32_t> freeList;
    Side<Velocity> vel;
    Side<Mass> mass;
    Side<Highlight> hl;
    Side<Spin> spin;
    std::array<Side<float>, kExtras> extras;
    RtColumn rt;
    std::vector<uint8_t> dirty;
    std::vector<uint32_t> dirtyList;
    std::vector<Event> queue;
    std::vector<std::function<void(uint32_t, float)>> handlers;
    std::vector<int32_t> tParent;
    std::vector<Transform> tLocal, tWorld;
    std::vector<uint32_t> created;

    explicit Store(const Config& c) : cfg(c) {}
    std::string name() const { return "soa"; }
    std::string info() const { return ""; }

    bool explode = false;
    void grow(size_t n) {
        vel.ensure(n); mass.ensure(n); hl.ensure(n); spin.ensure(n);
        if (explode) for (auto& x : extras) x.ensure(n);
    }
    uint32_t create(const Transform& t, uint32_t p) {
        uint32_t e;
        if (!freeList.empty()) { e = freeList.back(); freeList.pop_back(); }
        else {
            e = uint32_t(tr.size());
            tr.emplace_back(); bd.emplace_back(); sr.emplace_back();
            parent.push_back(0); idxInParent.push_back(0); alive.push_back(0); dirty.push_back(0);
            if (vel.slot.size() < tr.size()) grow(tr.size() + 4096);
        }
        tr[e] = t; updateBounds(t, bd[e]); sr[e] = {e, 0}; alive[e] = 1;
        link(e, p);
        return e;
    }
    void link(uint32_t e, uint32_t p) { parent[e] = p; idxInParent[e] = uint32_t(children[p].size()); children[p].push_back(e); }
    void unlink(uint32_t e) {
        auto& c = children[parent[e]];
        uint32_t i = idxInParent[e], last = c.back();
        c[i] = last; idxInParent[last] = i; c.pop_back();
    }

    void build(const Board& b) {
        children.assign(b.groups, {});
        explode = b.explode;
        tr.reserve(b.n + cfg.batch); bd.reserve(b.n + cfg.batch); sr.reserve(b.n + cfg.batch);
        grow(b.n + cfg.batch);
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) {
            uint32_t e = create(b.tr[i], b.parent[i]);
            if (b.flags[i] & Board::kVel) vel.add(e, {r.unit(), r.unit()});
            if (b.flags[i] & Board::kMass) mass.add(e, {0.5f + r.unit()});
            forEachExtra(b.combo[i], [&](auto N) { extras[N].add(e, float(N)); });
        }
        handlers.push_back([this](uint32_t e, float imp) { int32_t s = vel.slot[e]; if (s >= 0) vel.data[s].vx += imp; });
        created.resize(cfg.batch);
    }

    void sysVelocity() {
        for (size_t i = 0; i < vel.data.size(); ++i) {
            Transform& t = tr[vel.owner[i]];
            t.x += vel.data[i].vx * kDt; t.y += vel.data[i].vy * kDt;
        }
    }
    void passAll() { size_t n = tr.size(); for (size_t i = 0; i < n; ++i) updateBounds(tr[i], bd[i]); }
    void query3() {
        for (size_t i = 0; i < mass.data.size(); ++i) {
            uint32_t e = mass.owner[i];
            int32_t s = vel.slot[e];
            if (s < 0) continue;
            tr[e].x += vel.data[s].vx * mass.data[i].inv * kDt;
        }
    }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) hl.add(ids[i], {1, 1, 0, 1});
        for (uint32_t i = 0; i < k; ++i) hl.remove(ids[i]);
    }
    void attachOne(uint32_t id) { hl.add(id, {1, 1, 0, 1}); }
    void detachOne(uint32_t id) { hl.remove(id); }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) created[i] = create(makeTransform(r), i % cfg.groups);
        for (uint32_t i = 0; i < k; ++i) { unlink(created[i]); alive[created[i]] = 0; freeList.push_back(created[i]); }
    }
    float childrenSum(uint32_t g) { float s = 0; for (uint32_t c : children[g]) s += tr[c].x; return s; }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) { for (uint32_t i = 0; i < k; ++i) { unlink(ids[i]); link(ids[i], gs[i]); } }
    float randomRead(const uint32_t* ids, uint32_t k) { float s = 0; for (uint32_t i = 0; i < k; ++i) s += tr[ids[i]].x; return s; }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) { Transform& t = tr[ids[i]]; moveStep(t); g.move(ids[i], t.x, t.y); }
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            uint32_t e = ids[i];
            tr[e].x += 1;
            if (!dirty[e]) { dirty[e] = 1; dirtyList.push_back(e); }
        }
    }
    void collectDelta(Bytes& out) {
        for (uint32_t e : dirtyList) { out.putDelta(e, tr[e]); dirty[e] = 0; }
        dirtyList.clear();
    }
    void snapshot(Bytes& out) { for (uint32_t e = 0; e < tr.size(); ++e) if (alive[e]) out.putSnap(e, tr[e], bd[e], sr[e]); }
    void rtRegister() { rt.size = sizeof(Spin); }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            size_t off = rt.data.size();
            rt.data.resize(off + rt.size);
            Spin s{1, 0};
            std::memcpy(rt.data.data() + off, &s, rt.size);
            rt.owner.push_back(ids[i]);
        }
    }
    void rtIter() {
        std::byte* p = rt.data.data();
        size_t n = rt.owner.size(), sz = rt.size;
        for (size_t i = 0; i < n; ++i) spinStep(p + i * sz);
    }
    void ctRegister() {}
    void ctAttach(const uint32_t* ids, uint32_t k) { for (uint32_t i = 0; i < k; ++i) spin.add(ids[i], {1, 0}); }
    void ctIter() { for (auto& s : spin.data) s.phase += s.omega * kDt; }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) {
        queue.clear();
        for (uint32_t i = 0; i < k; ++i) queue.push_back({targets[i], imp[i]});
        for (const Event& e : queue) for (auto& h : handlers) h(e.target, e.impulse);
    }
    void passAllParallel(ThreadPool& pool, int threads) {
        size_t n = tr.size();
        pool.run(threads, [&](int i, int k) {
            auto [b, e] = splitRange(n, i, k);
            for (size_t j = b; j < e; ++j) updateBounds(tr[j], bd[j]);
        });
    }
    void buildTree(const Tree& t) { tParent = t.parent; tLocal = t.local; tWorld.resize(t.n); }
    void propagate() {
        size_t n = tParent.size();
        for (size_t i = 0; i < n; ++i) {
            int32_t p = tParent[i];
            if (p < 0) tWorld[i] = tLocal[i]; else compose(tWorld[p], tLocal[i], tWorld[i]);
        }
    }
    float worldX(uint32_t i) { return tWorld[i].x; }
};

