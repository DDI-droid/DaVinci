// spikes/ecs-bench/bench_entt.cpp at 9954272 as it was, without its main.
#pragma once
// EnTT v3.16 (sparse-set storage). --variant group uses an owning group for the 3-component query.
// No built-in hierarchy: Parent/Children components. Runtime type: a named byte-blob storage.

#include "harness.hpp"

#include <entt/entt.hpp>

// Default ids hold 2^20 entities; ENTT64 switches to the 64-bit id type for the 10M run.
#ifdef ENTT64
enum class Ent : std::uint64_t {};
#else
using Ent = entt::entity;
#endif
using Registry = entt::basic_registry<Ent>;

struct ParentRef { Ent p; uint32_t idx; };
struct Children { std::vector<Ent> list; };
struct TreeParent { Ent p; };
struct Blob8 { alignas(4) std::byte b[8]; };
struct HitEvent { Ent target; float impulse; };

struct Store {
    const Config& cfg;
    bool useGroup;
    Registry reg;
    entt::dispatcher dispatcher;
    std::vector<Ent> groups, elems, created, treeNodes;
    std::vector<uint32_t> denseOf, depthOf;
    std::vector<uint8_t> dirty;
    std::vector<Ent> dirtyList;
    entt::basic_storage<Blob8, Ent>* rspin = nullptr;

    explicit Store(const Config& c) : cfg(c), useGroup(c.variant == "group") {}
#ifdef ENTT64
    std::string name() const { return useGroup ? "entt64_group" : "entt64"; }
#else
    std::string name() const { return useGroup ? "entt_group" : "entt"; }
#endif
    std::string info() const { return ""; }

    static size_t idx(Ent e) { return size_t(entt::to_entity(e)); }
    void mapDense(Ent e, uint32_t d) { if (idx(e) >= denseOf.size()) denseOf.resize(idx(e) + 1024, ~0u); denseOf[idx(e)] = d; }
    void onUpdate(Registry&, Ent e) {
        size_t i = idx(e);
        if (i >= dirty.size()) dirty.resize(i + 1024, 0);
        if (!dirty[i]) { dirty[i] = 1; dirtyList.push_back(e); }
    }
    void onHit(const HitEvent& ev) { reg.get<Velocity>(ev.target).vx += ev.impulse; }
    void link(Ent e, Ent p) {
        auto& c = reg.get<Children>(p).list;
        reg.emplace_or_replace<ParentRef>(e, p, uint32_t(c.size()));
        c.push_back(e);
    }
    void unlink(Ent e) {
        auto& pr = reg.get<ParentRef>(e);
        auto& c = reg.get<Children>(pr.p).list;
        Ent last = c.back();
        c[pr.idx] = last; reg.get<ParentRef>(last).idx = pr.idx; c.pop_back();
    }
    Ent makeElement(const Transform& t, Ent p, uint32_t id) {
        Ent e = reg.create();
        Bounds b; updateBounds(t, b);
        reg.emplace<Transform>(e, t); reg.emplace<Bounds>(e, b); reg.emplace<StrokeRef>(e, StrokeRef{id, 0});
        link(e, p);
        return e;
    }

    void build(const Board& b) {
        groups.resize(b.groups);
        for (auto& g : groups) { g = reg.create(); reg.emplace<Children>(g); }
        elems.resize(b.n);
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) {
            Ent e = makeElement(b.tr[i], groups[b.parent[i]], i);
            if (b.flags[i] & Board::kVel) reg.emplace<Velocity>(e, Velocity{r.unit(), r.unit()});
            if (b.flags[i] & Board::kMass) reg.emplace<Mass>(e, Mass{0.5f + r.unit()});
            forEachExtra(b.combo[i], [&](auto N) { reg.emplace<Extra<decltype(N)::value>>(e, Extra<decltype(N)::value>{float(N)}); });
            elems[i] = e;
            mapDense(e, i);
        }
        if (useGroup) reg.group<Transform, Velocity, Mass>();
        reg.on_update<Transform>().connect<&Store::onUpdate>(*this);
        dispatcher.sink<HitEvent>().connect<&Store::onHit>(*this);
        created.resize(cfg.batch);
    }

    void sysVelocity() { reg.view<Transform, const Velocity>().each([](Transform& t, const Velocity& v) { t.x += v.vx * kDt; t.y += v.vy * kDt; }); }
    void passAll() { reg.view<const Transform, Bounds>().each([](const Transform& t, Bounds& b) { updateBounds(t, b); }); }
    void query3() {
        auto fn = [](Transform& t, const Velocity& v, const Mass& m) { t.x += v.vx * m.inv * kDt; };
        if (useGroup) reg.group<Transform, Velocity, Mass>().each(fn);
        else reg.view<Transform, const Velocity, const Mass>().each(fn);
    }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) reg.emplace<Highlight>(elems[ids[i]], Highlight{1, 1, 0, 1});
        for (uint32_t i = 0; i < k; ++i) reg.erase<Highlight>(elems[ids[i]]);
    }
    void attachOne(uint32_t id) { reg.emplace<Highlight>(elems[id], Highlight{1, 1, 0, 1}); }
    void detachOne(uint32_t id) { reg.erase<Highlight>(elems[id]); }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) created[i] = makeElement(makeTransform(r), groups[i % cfg.groups], i);
        for (uint32_t i = 0; i < k; ++i) { unlink(created[i]); reg.destroy(created[i]); }
    }
    float childrenSum(uint32_t g) {
        auto& ts = reg.storage<Transform>();
        float s = 0;
        for (Ent c : reg.get<Children>(groups[g]).list) s += ts.get(c).x;
        return s;
    }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) { for (uint32_t i = 0; i < k; ++i) { unlink(elems[ids[i]]); link(elems[ids[i]], groups[gs[i]]); } }
    float randomRead(const uint32_t* ids, uint32_t k) {
        auto& ts = reg.storage<Transform>();
        float s = 0;
        for (uint32_t i = 0; i < k; ++i) s += ts.get(elems[ids[i]]).x;
        return s;
    }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        auto& ts = reg.storage<Transform>();
        for (uint32_t i = 0; i < k; ++i) { Transform& t = ts.get(elems[ids[i]]); moveStep(t); g.move(ids[i], t.x, t.y); }
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) { for (uint32_t i = 0; i < k; ++i) reg.patch<Transform>(elems[ids[i]], [](Transform& t) { t.x += 1; }); }
    void collectDelta(Bytes& out) {
        auto& ts = reg.storage<Transform>();
        for (Ent e : dirtyList) { out.putDelta(denseOf[idx(e)], ts.get(e)); dirty[idx(e)] = 0; }
        dirtyList.clear();
    }
    void snapshot(Bytes& out) {
        reg.view<const Transform, const Bounds, const StrokeRef>().each([&](Ent e, const Transform& t, const Bounds& b, const StrokeRef& s) {
            out.putSnap(denseOf[idx(e)], t, b, s);
        });
    }
    void rtRegister() { rspin = &reg.storage<Blob8>(entt::hashed_string::value("RSpin")); }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        Blob8 blob; Spin s{1, 0}; std::memcpy(blob.b, &s, sizeof s);
        for (uint32_t i = 0; i < k; ++i) rspin->emplace(elems[ids[i]], blob);
    }
    void rtIter() { for (auto& blob : *rspin) spinStep(blob.b); }
    void ctRegister() { reg.storage<Spin>(); }
    void ctAttach(const uint32_t* ids, uint32_t k) { for (uint32_t i = 0; i < k; ++i) reg.emplace<Spin>(elems[ids[i]], Spin{1, 0}); }
    void ctIter() { for (auto& s : reg.storage<Spin>()) s.phase += s.omega * kDt; }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) dispatcher.enqueue<HitEvent>(elems[targets[i]], imp[i]);
        dispatcher.update<HitEvent>();
    }
    void passAllParallel(ThreadPool& pool, int threads) {
        auto& ts = reg.storage<Transform>();
        auto& bs = reg.storage<Bounds>();
        size_t n = ts.size();
        const Ent* ents = ts.data();
        pool.run(threads, [&](int i, int k) {
            auto [b, e] = splitRange(n, i, k);
            for (size_t j = b; j < e; ++j) updateBounds(ts.get(ents[j]), bs.get(ents[j]));
        });
    }
    void buildTree(const Tree& t) {
        treeNodes.resize(t.n);
        for (uint32_t i = 0; i < t.n; ++i) {
            Ent e = reg.create();
            reg.emplace<LocalT>(e, LocalT{t.local[i]});
            reg.emplace<WorldT>(e);
            reg.emplace<TreeParent>(e, TreeParent{t.parent[i] < 0 ? Ent{entt::null} : treeNodes[t.parent[i]]});
            if (idx(e) >= depthOf.size()) depthOf.resize(idx(e) + 1024, 0);
            depthOf[idx(e)] = t.depth[i];
            treeNodes[i] = e;
        }
        reg.sort<WorldT>([this](const Ent l, const Ent r) { return depthOf[idx(l)] < depthOf[idx(r)]; });
    }
    void propagate() {
        auto& ws = reg.storage<WorldT>();
        auto& ls = reg.storage<LocalT>();
        auto& ps = reg.storage<TreeParent>();
        for (auto [e, w] : ws.each()) {
            const LocalT& l = ls.get(e);
            Ent p = ps.get(e).p;
            if (p == entt::null) w.t = l.t; else compose(ws.get(p).t, l.t, w.t);
        }
    }
    float worldX(uint32_t i) { return reg.get<WorldT>(treeNodes[i]).t.x; }
};

