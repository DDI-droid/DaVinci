// Prototype DaVinci store on the shared harness. Hot components in archetype tables, toggled and agent components in
// sparse pools. Extra mode "treeinc" measures propagation down changed subtrees only.

#include "../harness.hpp"
#include "store.hpp"

#include <array>

using dv::CompId;
using dv::Entity;
using dv::Storage;

struct Event { Entity target; float impulse; };
struct Handler { void (*fn)(void*, Entity, float); void* ctx; };

constexpr uint8_t kRepBit = 0, kSpatialBit = 1, kTreeBit = 2;

struct Store {
    const Config& cfg;
    dv::World w;
    CompId cT = 0, cB = 0, cS = 0, cV = 0, cM = 0, cHL = 0, cSpin = 0, cRSpin = 0, cL = 0, cW = 0;
    std::array<CompId, kExtras> cX{};
    uint64_t mTBS = 0;
    uint32_t tTBS = 0;
    std::vector<Entity> created;
    std::vector<Event> queue;
    std::vector<Handler> handlers;
    std::vector<uint32_t> csrOff, csrKids, stamp;
    uint32_t epoch = 0;

    bool prefetch;
    explicit Store(const Config& c) : cfg(c), prefetch(c.variant.find("prefetch") != std::string::npos) {}
    std::string name() const { return prefetch ? "davinci_store_prefetch" : "davinci_store"; }
    std::string info() const { return "tables=" + std::to_string(w.tables.size()) + " pools=" + std::to_string(w.pools.size()); }

    void registerBase() {
        cT = w.component<Transform>("Transform", Storage::Table);
        cB = w.component<Bounds>("Bounds", Storage::Table);
        cS = w.component<StrokeRef>("StrokeRef", Storage::Table);
        cV = w.component<Velocity>("Velocity", Storage::Table);
        cM = w.component<Mass>("Mass", Storage::Table);
        cHL = w.component<Highlight>("Highlight", Storage::Sparse);
        cSpin = w.component<Spin>("Spin", Storage::Sparse);
        for (int i = 0; i < kExtras; ++i) cX[size_t(i)] = w.component<float>("Extra" + std::to_string(i), Storage::Sparse);
        mTBS = (1ull << cT) | (1ull << cB) | (1ull << cS);
    }

    void build(const Board& b) {
        registerBase();
        w.ensureParents(b.groups);
        uint64_t mV = 1ull << cV, mM = 1ull << cM;
        size_t counts[4] = {0, 0, 0, 0};
        for (uint32_t i = 0; i < b.n; ++i) counts[(b.flags[i] & Board::kVel ? 1 : 0) | (b.flags[i] & Board::kMass ? 2 : 0)]++;
        uint32_t tab[4];
        for (int k = 0; k < 4; ++k) {
            tab[k] = w.tableFor(mTBS | (k & 1 ? mV : 0) | (k & 2 ? mM : 0));
            w.reserveRows(tab[k], counts[k] + (k == 0 ? cfg.batch : 0));
        }
        tTBS = tab[0];
        w.reserveEntities(b.n + cfg.batch);
        w.pool(cHL).reserveIds(b.n + cfg.batch);
        w.pool(cSpin).reserveIds(b.n + cfg.batch);
        if (b.explode) for (CompId x : cX) w.pool(x).reserveIds(b.n + cfg.batch);
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) {
            int k = (b.flags[i] & Board::kVel ? 1 : 0) | (b.flags[i] & Board::kMass ? 2 : 0);
            Entity e = w.create(tab[k]);
            dv::Table& t = w.tables[tab[k]];
            uint32_t row = t.rows() - 1;
            t.col<Transform>(cT)[row] = b.tr[i];
            updateBounds(b.tr[i], t.col<Bounds>(cB)[row]);
            t.col<StrokeRef>(cS)[row] = {e, 0};
            if (k & 1) t.col<Velocity>(cV)[row] = {r.unit(), r.unit()};
            if (k & 2) t.col<Mass>(cM)[row] = {0.5f + r.unit()};
            w.link(e, b.parent[i]);
            forEachExtra(b.combo[i], [&](auto N) { float v = float(N); w.sparseAdd(e, cX[N], &v); });
        }
        handlers.push_back({[](void* ctx, Entity e, float imp) {
            Store& s = *static_cast<Store*>(ctx);
            uint32_t l = s.w.loc[e];
            dv::Table& t = s.w.tables[l >> dv::kRowBits];
            if (t.has(s.cV)) t.col<Velocity>(s.cV)[l & dv::kRowMask].vx += imp;
        }, this});
        created.resize(cfg.batch);
    }

    void sysVelocity() {
        w.each((1ull << cT) | (1ull << cV), [&](dv::Table& t) {
            Transform* tr = t.col<Transform>(cT);
            const Velocity* v = t.col<Velocity>(cV);
            for (uint32_t i = 0, n = t.rows(); i < n; ++i) { tr[i].x += v[i].vx * kDt; tr[i].y += v[i].vy * kDt; }
        });
    }
    void passAll() {
        w.each((1ull << cT) | (1ull << cB), [&](dv::Table& t) {
            const Transform* tr = t.col<Transform>(cT);
            Bounds* bd = t.col<Bounds>(cB);
            for (uint32_t i = 0, n = t.rows(); i < n; ++i) updateBounds(tr[i], bd[i]);
        });
    }
    void query3() {
        w.each((1ull << cT) | (1ull << cV) | (1ull << cM), [&](dv::Table& t) {
            Transform* tr = t.col<Transform>(cT);
            const Velocity* v = t.col<Velocity>(cV);
            const Mass* m = t.col<Mass>(cM);
            for (uint32_t i = 0, n = t.rows(); i < n; ++i) tr[i].x += v[i].vx * m[i].inv * kDt;
        });
    }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        Highlight h{1, 1, 0, 1};
        dv::Pool& p = w.pool(cHL);
        for (uint32_t i = 0; i < k; ++i) p.add(ids[i], &h);
        for (uint32_t i = 0; i < k; ++i) p.remove(ids[i]);
    }
    void attachOne(uint32_t id) { Highlight h{1, 1, 0, 1}; w.sparseAdd(id, cHL, &h); }
    void detachOne(uint32_t id) { w.sparseRemove(id, cHL); }
    void createDestroy(uint32_t k, Rng& r) {
        dv::Table& t = w.tables[tTBS];
        for (uint32_t i = 0; i < k; ++i) {
            Entity e = w.create(tTBS);
            uint32_t row = t.rows() - 1;
            Transform tr = makeTransform(r);
            t.col<Transform>(cT)[row] = tr;
            updateBounds(tr, t.col<Bounds>(cB)[row]);
            t.col<StrokeRef>(cS)[row] = {e, 0};
            w.link(e, i % cfg.groups);
            created[i] = e;
        }
        for (uint32_t i = 0; i < k; ++i) {
            Entity e = created[i];
            w.removeRow(e);
            w.unlink(e);
            w.loc[e] = dv::kDead;
            w.freeIds.push_back(e);
        }
    }
    float childrenSum(uint32_t g) { float s = 0; for (Entity c : w.children[g]) s += w.get<Transform>(c, cT).x; return s; }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) { for (uint32_t i = 0; i < k; ++i) { w.unlink(ids[i]); w.link(ids[i], gs[i]); } }
    // Batched id access: with --variant prefetch, loc is prefetched 16 ids ahead and the row 8 ids ahead.
    void ahead(const uint32_t* ids, uint32_t i, uint32_t k, int rw, bool dirtyToo) {
        if (!prefetch) return;
        if (i + 16 < k) w.prefetchLoc(ids[i + 16]);
        if (i + 8 < k) { w.prefetchComp(ids[i + 8], cT, rw); if (dirtyToo) __builtin_prefetch(&w.dirty[ids[i + 8]], 1); }
    }
    float randomRead(const uint32_t* ids, uint32_t k) {
        float s = 0;
        for (uint32_t i = 0; i < k; ++i) { ahead(ids, i, k, 0, false); s += w.get<Transform>(ids[i], cT).x; }
        return s;
    }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) { ahead(ids, i, k, 1, true); moveStep(w.get<Transform>(ids[i], cT)); w.markChanged(ids[i], kSpatialBit); }
        w.drainChanged(kSpatialBit, [&](Entity e) { const Transform& t = w.get<Transform>(e, cT); g.move(e, t.x, t.y); });
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) { ahead(ids, i, k, 1, true); w.get<Transform>(ids[i], cT).x += 1; w.markChanged(ids[i], kRepBit); }
    }
    void collectDelta(Bytes& out) { w.drainChanged(kRepBit, [&](Entity e) { out.putDelta(e, w.get<Transform>(e, cT)); }); }
    void snapshot(Bytes& out) {
        w.each(mTBS, [&](dv::Table& t) {
            const Transform* tr = t.col<Transform>(cT);
            const Bounds* bd = t.col<Bounds>(cB);
            const StrokeRef* sr = t.col<StrokeRef>(cS);
            for (uint32_t i = 0, n = t.rows(); i < n; ++i) out.putSnap(t.ids[i], tr[i], bd[i], sr[i]);
        });
    }
    void rtRegister() {
        cRSpin = w.registerComponent("RSpin", 8, 4, Storage::Sparse,
                                     {{"omega", "float", 0, 4}, {"phase", "float", 4, 4}});
        w.pool(cRSpin).reserveIds(w.loc.size());
    }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        Spin s{1, 0};
        dv::Pool& p = w.pool(cRSpin);
        for (uint32_t i = 0; i < k; ++i) p.add(ids[i], &s);
    }
    void rtIter() {
        dv::Pool& p = w.pool(cRSpin);
        std::byte* d = p.data.ptr();
        size_t n = p.owner.size(), sz = p.data.elem;
        for (size_t i = 0; i < n; ++i) spinStep(d + i * sz);
    }
    void ctRegister() {}
    void ctAttach(const uint32_t* ids, uint32_t k) {
        Spin s{1, 0};
        dv::Pool& p = w.pool(cSpin);
        for (uint32_t i = 0; i < k; ++i) p.add(ids[i], &s);
    }
    void ctIter() {
        dv::Pool& p = w.pool(cSpin);
        Spin* s = reinterpret_cast<Spin*>(p.data.ptr());
        for (size_t i = 0, n = p.owner.size(); i < n; ++i) s[i].phase += s[i].omega * kDt;
    }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) {
        queue.clear();
        for (uint32_t i = 0; i < k; ++i) queue.push_back({targets[i], imp[i]});
        for (const Event& e : queue) for (const Handler& h : handlers) h.fn(h.ctx, e.target, e.impulse);
    }
    void passAllParallel(ThreadPool& pool, int threads) {
        std::vector<dv::Table*> ts;
        std::vector<size_t> start;
        size_t total = 0;
        w.each((1ull << cT) | (1ull << cB), [&](dv::Table& t) { ts.push_back(&t); start.push_back(total); total += t.rows(); });
        pool.run(threads, [&](int i, int k) {
            auto [b, e] = splitRange(total, i, k);
            for (size_t ti = 0; ti < ts.size(); ++ti) {
                size_t s0 = start[ti], s1 = s0 + ts[ti]->rows();
                size_t lo = std::max(b, s0), hi = std::min(e, s1);
                if (lo >= hi) continue;
                const Transform* tr = ts[ti]->col<Transform>(cT);
                Bounds* bd = ts[ti]->col<Bounds>(cB);
                for (size_t j = lo - s0; j < hi - s0; ++j) updateBounds(tr[j], bd[j]);
            }
        });
    }

    void buildTree(const Tree& t) {
        cL = w.component<LocalT>("LocalT", Storage::Table);
        cW = w.component<WorldT>("WorldT", Storage::Table);
        uint32_t tab = w.tableFor((1ull << cL) | (1ull << cW));
        w.reserveRows(tab, t.n);
        w.reserveEntities(t.n);
        dv::Table& tb = w.tables[tab];
        for (uint32_t i = 0; i < t.n; ++i) {
            Entity e = w.create(tab);
            tb.col<LocalT>(cL)[tb.rows() - 1] = {t.local[i]};
            w.parent[e] = t.parent[i] < 0 ? dv::kDead : uint32_t(t.parent[i]);
        }
        csrOff.assign(t.n + 1, 0);
        for (uint32_t i = 0; i < t.n; ++i) if (t.parent[i] >= 0) csrOff[size_t(t.parent[i]) + 1]++;
        for (uint32_t i = 0; i < t.n; ++i) csrOff[i + 1] += csrOff[i];
        csrKids.resize(csrOff[t.n]);
        std::vector<uint32_t> fill(csrOff.begin(), csrOff.end() - 1);
        for (uint32_t i = 0; i < t.n; ++i) if (t.parent[i] >= 0) csrKids[fill[size_t(t.parent[i])]++] = i;
        stamp.assign(t.n, 0);
    }
    void propagate() {
        for (auto& tb : w.tables) {
            if (!tb.has(cL)) continue;
            const LocalT* l = tb.col<LocalT>(cL);
            WorldT* wt = tb.col<WorldT>(cW);
            for (uint32_t r = 0, n = tb.rows(); r < n; ++r) {
                uint32_t p = w.parent[tb.ids[r]];
                if (p == dv::kDead) wt[r].t = l[r].t;
                else compose(wt[w.loc[p] & dv::kRowMask].t, l[r].t, wt[r].t);
            }
        }
    }
    // Recomputes only the subtrees under nodes marked kTreeBit; ancestors first, by BFS row order.
    void propagateChanged() {
        auto& ch = w.changed[kTreeBit];
        std::sort(ch.begin(), ch.end());
        ++epoch;
        std::vector<Entity> stack;
        for (Entity root : ch) {
            w.dirty[root] &= uint8_t(~(1u << kTreeBit));
            if (stamp[root] == epoch) continue;
            stack.push_back(root);
            while (!stack.empty()) {
                Entity u = stack.back(); stack.pop_back();
                stamp[u] = epoch;
                uint32_t p = w.parent[u];
                WorldT& wu = w.get<WorldT>(u, cW);
                const LocalT& lu = w.get<LocalT>(u, cL);
                if (p == dv::kDead) wu.t = lu.t; else compose(w.get<WorldT>(p, cW).t, lu.t, wu.t);
                for (uint32_t i = csrOff[u]; i < csrOff[u + 1]; ++i) stack.push_back(csrKids[i]);
            }
        }
        ch.clear();
    }
    float worldX(uint32_t i) { return w.get<WorldT>(i, cW).t.x; }
};

// Changes 1% of local transforms per frame and times propagation down the changed subtrees only.
int runTreeInc(const Config& cfg) {
    Stats st;
    Store s(cfg);
    st.who = s.name();
    Tree tree = makeTree(cfg.n, cfg.depth);
    s.buildTree(tree);
    s.propagate();
    std::vector<Transform> local = tree.local;
    Sampler sampler(tree.n, 23);
    Rng rng(29);
    uint32_t k = std::max(1u, tree.n / 100);
    std::string key = "f_propagate_changed_1pct_depth_" + std::to_string(cfg.depth);
    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        const uint32_t* ids = sampler.take(k);
        for (uint32_t i = 0; i < k; ++i) {
            Entity e = ids[i];
            LocalT& l = s.w.get<LocalT>(e, s.cL);
            l.t.x += 0.01f * rng.unit();
            local[e] = l.t;
            s.w.markChanged(e, kTreeBit);
        }
        Timer t; s.propagateChanged();
        if (f >= cfg.warmup) st.add(key, t.us());
    }
    std::vector<Transform> ref(tree.n);
    for (uint32_t i = 0; i < tree.n; ++i) {
        if (tree.parent[i] < 0) ref[i] = local[i];
        else compose(ref[size_t(tree.parent[i])], local[i], ref[i]);
    }
    uint32_t bad = 0;
    Rng r(5);
    for (int i = 0; i < 1000; ++i) {
        uint32_t id = r.below(tree.n);
        if (std::fabs(s.worldX(id) - ref[id].x) > 1e-2f * (1 + std::fabs(ref[id].x))) ++bad;
    }
    st.scalar("f_inc_mismatches_of_1000", bad);
    st.print();
    return 0;
}

int main(int argc, char** argv) {
    Config cfg = parseArgs(argc, argv);
    if (cfg.mode == "treeinc") return runTreeInc(cfg);
    return runBench<Store>(argc, argv);
}
