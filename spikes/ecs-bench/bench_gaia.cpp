// gaia-ecs v1.0.0 (archetype chunks). Parent (non-fragmenting) hierarchy, the library's recommended default.
// No custom event dispatch: observers cover OnAdd/OnDel/OnSet only, so k is not run.

#include "harness.hpp"

#include <optional>

#include <gaia.h>

using namespace gaia;

struct Store {
    static constexpr bool kNoEvents = true;
    const Config& cfg;
    ecs::World w;
    std::vector<ecs::Entity> groups, elems, created, treeNodes;
    std::vector<uint32_t> denseOf;
    std::optional<ecs::Query> qA, qB, qC, qSnap, qSpin, qR, qProp;
    ecs::Entity obs = ecs::EntityBad, rspin = ecs::EntityBad;
    std::vector<uint8_t> dirty;
    std::vector<ecs::Entity> dirtyList;
    int mtThreads = -1;
    bool reparentOk = false;

    explicit Store(const Config& c) : cfg(c) {}
    std::string name() const { return "gaia"; }
    std::string info() const { return std::string("reparent_replaces_parent=") + (reparentOk ? "yes" : "NO") + "; k: no custom event dispatch"; }

    void mapDense(ecs::Entity e, uint32_t d) { if (e.id() >= denseOf.size()) denseOf.resize(e.id() + 1024, ~0u); denseOf[e.id()] = d; }
    ecs::Entity makeElement(const Transform& t, ecs::Entity parent, uint32_t id, uint8_t flags, uint16_t combo, Rng* r) {
        ecs::Entity e = w.add();
        {
            auto b = w.build(e);
            b.add<Transform>().add<Bounds>().add<StrokeRef>();
            if (flags & Board::kVel) b.add<Velocity>();
            if (flags & Board::kMass) b.add<Mass>();
            forEachExtra(combo, [&](auto N) { b.add<Extra<decltype(N)::value>>(); });
            b.commit();
        }
        Bounds bd; updateBounds(t, bd);
        w.mut<Transform>(e) = t; w.mut<Bounds>(e) = bd; w.mut<StrokeRef>(e) = StrokeRef{id, 0};
        if (flags & Board::kVel) w.mut<Velocity>(e) = Velocity{r->unit(), r->unit()};
        if (flags & Board::kMass) w.mut<Mass>(e) = Mass{0.5f + r->unit()};
        w.add(e, ecs::Pair(ecs::Parent, parent));
        return e;
    }

    void build(const Board& b) {
        groups.resize(b.groups);
        for (auto& g : groups) g = w.add();
        elems.resize(b.n);
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) { elems[i] = makeElement(b.tr[i], groups[b.parent[i]], i, b.flags[i], b.combo[i], &r); mapDense(elems[i], i); }
        qA = w.query().all<Transform&>().all<const Velocity>();
        qB = w.query().all<const Transform>().all<Bounds&>();
        qC = w.query().all<Transform&>().all<const Velocity>().all<const Mass>();
        qSnap = w.query().all<const Transform>().all<const Bounds>().all<const StrokeRef>();
        obs = w.observer().event(ecs::ObserverEvent::OnSet).all<Transform>().on_each([this](ecs::Iter& it) {
            auto ents = it.view<ecs::Entity>();
            GAIA_EACH(it) {
                ecs::Entity e = ents[i];
                if (e.id() >= dirty.size()) dirty.resize(e.id() + 1024, 0);
                if (!dirty[e.id()]) { dirty[e.id()] = 1; dirtyList.push_back(e); }
            }
        }).entity();
        w.enable(obs, false);
        ecs::Entity e3 = elems[3], p0 = w.target(e3, ecs::Parent);
        ecs::Entity np = groups[(p0 == groups[0]) ? 1 : 0];
        w.add(e3, ecs::Pair(ecs::Parent, np));
        reparentOk = w.target(e3, ecs::Parent) == np;
        created.resize(cfg.batch);
    }

    void sysVelocity() { qA->each([](Transform& t, const Velocity& v) { t.x += v.vx * kDt; t.y += v.vy * kDt; }); }
    void passAll() { qB->each([](const Transform& t, Bounds& b) { updateBounds(t, b); }); }
    void query3() { qC->each([](Transform& t, const Velocity& v, const Mass& m) { t.x += v.vx * m.inv * kDt; }); }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) w.add<Highlight>(elems[ids[i]], {1, 1, 0, 1});
        for (uint32_t i = 0; i < k; ++i) w.del<Highlight>(elems[ids[i]]);
    }
    void attachOne(uint32_t id) { w.add<Highlight>(elems[id], {1, 1, 0, 1}); }
    void detachOne(uint32_t id) { w.del<Highlight>(elems[id]); }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) created[i] = makeElement(makeTransform(r), groups[i % cfg.groups], i, 0, 0, &r);
        for (uint32_t i = 0; i < k; ++i) w.del(created[i]);
    }
    float childrenSum(uint32_t g) {
        float s = 0;
        w.sources(ecs::Parent, groups[g], [&](ecs::Entity c) { s += w.get<Transform>(c).x; });
        return s;
    }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) { for (uint32_t i = 0; i < k; ++i) w.add(elems[ids[i]], ecs::Pair(ecs::Parent, groups[gs[i]])); }
    float randomRead(const uint32_t* ids, uint32_t k) { float s = 0; for (uint32_t i = 0; i < k; ++i) s += w.get<Transform>(elems[ids[i]]).x; return s; }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) { Transform& t = w.mut<Transform>(elems[ids[i]]); moveStep(t); g.move(ids[i], t.x, t.y); }
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        w.enable(obs, true);
        for (uint32_t i = 0; i < k; ++i) { ecs::Entity e = elems[ids[i]]; Transform t = w.get<Transform>(e); t.x += 1; w.acc_mut(e).set<Transform>(t); }
        w.enable(obs, false);
    }
    void collectDelta(Bytes& out) {
        for (ecs::Entity e : dirtyList) { out.putDelta(denseOf[e.id()], w.get<Transform>(e)); dirty[e.id()] = 0; }
        dirtyList.clear();
    }
    void snapshot(Bytes& out) {
        qSnap->each([&](ecs::Iter& it) {
            auto ents = it.view<ecs::Entity>();
            auto t = it.view<Transform>(); auto b = it.view<Bounds>(); auto s = it.view<StrokeRef>();
            GAIA_EACH(it) out.putSnap(denseOf[ents[i].id()], t[i], b[i], s[i]);
        });
    }
    void rtRegister() {
        ecs::ComponentDesc desc{};
        desc.name = util::str_view("RSpin", 5);
        desc.size = sizeof(Spin);
        desc.alig = alignof(Spin);
        desc.storageType = ecs::DataStorageType::Table;
        const ecs::RuntimeFieldInit fields[] = {{util::str_view("omega", 5), ecs::F32, 0, 0}, {util::str_view("phase", 5), ecs::F32, 4, 0}};
        desc.runtimeType.fields = fields;
        desc.runtimeType.fieldCount = 2;
        rspin = w.add(desc).entity;
    }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        Spin s{1, 0};
        for (uint32_t i = 0; i < k; ++i) w.add_raw(elems[ids[i]], rspin, &s, sizeof s);
        qR = w.query().all(rspin, ecs::QueryTermOptions{}.write());
    }
    void rtIter() {
        qR->each([](ecs::Iter& it) {
            auto v = it.view_raw_mut(0);
            for (uint32_t i = 0; i < v.cnt; ++i) spinStep(reinterpret_cast<std::byte*>(v.pData + size_t(i) * v.elemSize));
        });
    }
    void ctRegister() { (void)w.add<Spin>(); }
    void ctAttach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) w.add<Spin>(elems[ids[i]], {1, 0});
        qSpin = w.query().all<Spin&>();
    }
    void ctIter() { qSpin->each([](Spin& s) { s.phase += s.omega * kDt; }); }
    void emitEvents(const uint32_t*, const float*, uint32_t) {}
    void passAllParallel(ThreadPool&, int threads) {
        if (threads != mtThreads) { mt::ThreadPool::get().set_max_workers(uint32_t(threads), uint32_t(threads)); mtThreads = threads; }
        auto fn = [](const Transform& t, Bounds& b) { updateBounds(t, b); };
        if (threads <= 1) qB->each(fn); else qB->each(fn, ecs::QueryExecType::Parallel);
    }
    void buildTree(const Tree& t) {
        treeNodes.resize(t.n);
        for (uint32_t i = 0; i < t.n; ++i) {
            ecs::Entity e = w.add();
            { auto b = w.build(e); b.add<LocalT>().add<WorldT>(); b.commit(); }
            w.mut<LocalT>(e) = LocalT{t.local[i]};
            if (t.parent[i] >= 0) w.add(e, ecs::Pair(ecs::Parent, treeNodes[t.parent[i]]));
            treeNodes[i] = e;
        }
        qProp = w.query().all<const LocalT>().all<WorldT&>();
        qProp->order_by(ecs::Parent, ecs::TravOrder::Down);
    }
    void propagate() {
        qProp->each([&](ecs::Entity e) {
            ecs::Entity p = w.target(e, ecs::Parent);
            const LocalT& l = w.get<LocalT>(e);
            WorldT& wt = w.mut<WorldT>(e);
            if (p != ecs::EntityBad) compose(w.get<WorldT>(p).t, l.t, wt.t); else wt.t = l.t;
        });
    }
    float worldX(uint32_t i) { return w.get<WorldT>(treeNodes[i]).t.x; }
};

int main(int argc, char** argv) { return runBench<Store>(argc, argv); }
