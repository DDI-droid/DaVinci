// spikes/ecs-bench/davinci-store/bench_flecs_traits.cpp at 9954272 as it was, without its main.
#pragma once
// flecs v4.2. Variant containing "traits" marks Highlight and Extra<N> DontFragment (sparse, no table moves).

#include "harness.hpp"

#include "flecs.h"

struct HitEvent { float impulse; };

struct Store {
    const Config& cfg;
    bool parentMode, traits;
    flecs::world world;
    std::vector<flecs::entity> groups, elems, created, treeNodes;
    std::vector<uint32_t> denseOf;
    flecs::query<Transform, const Velocity> qA;
    flecs::query<const Transform, Bounds> qB;
    flecs::query<Transform, const Velocity, const Mass> qC;
    flecs::query<> qChildren;
    flecs::query<const Transform, const Bounds, const StrokeRef> qSnap;
    flecs::query<const Transform> qRead;
    flecs::query<Spin> qSpin;
    flecs::query<const LocalT, const WorldT*, WorldT> qProp;
    flecs::observer obs;
    flecs::system mtSys;
    int mtThreads = -1;
    ecs_entity_t rspin = 0;
    ecs_query_t* qR = nullptr;
    std::vector<uint8_t> dirty;
    std::vector<flecs::entity_t> dirtyList;
    Rng rng{11};
    double tableRows = 0;

    explicit Store(const Config& c) : cfg(c), parentMode(c.variant.rfind("parent", 0) == 0), traits(c.variant.find("traits") != std::string::npos) {
        world.component<Transform>(); world.component<Bounds>(); world.component<StrokeRef>();
        world.component<Velocity>(); world.component<Mass>(); world.component<Highlight>();
        world.component<LocalT>(); world.component<WorldT>();
        if (traits) {
            world.component<Highlight>().add(flecs::DontFragment);
            [&]<int... Ns>(std::integer_sequence<int, Ns...>) { (world.component<Extra<Ns>>().add(flecs::DontFragment), ...); }(std::make_integer_sequence<int, kExtras>{});
        }
    }
    std::string name() const { return std::string(parentMode ? "flecs_parent" : "flecs_childof") + (cfg.variant.find("_imm") != std::string::npos ? "_imm" : "") + (traits ? "_traits" : ""); }
    std::string info() const { return "tables=" + std::to_string(ecs_get_world_info(world)->table_count) + " table_change_rows=" + std::to_string(tableRows); }

    flecs::entity makeChild(flecs::world& w, flecs::entity p) { return parentMode ? w.entity(flecs::Parent{p}, nullptr) : w.entity().child_of(p); }
    flecs::entity makeChild(flecs::entity p) { return makeChild(world, p); }
    void setParent(flecs::entity e, flecs::entity p) { if (parentMode) e.set<flecs::Parent>({p}); else e.child_of(p); }
    void mapDense(flecs::entity e, uint32_t d) {
        size_t i = size_t(uint32_t(e.id()));
        if (i >= denseOf.size()) denseOf.resize(i + 1024, ~0u);
        denseOf[i] = d;
    }
    uint32_t dense(flecs::entity_t e) const { return denseOf[size_t(uint32_t(e))]; }

    void build(const Board& b) {
        groups.resize(b.groups);
        for (auto& g : groups) g = world.entity();
        elems.resize(b.n);
        Rng r(3);
        bool immediate = cfg.variant.find("_imm") != std::string::npos;
        flecs::world stage = immediate ? world : world.get_stage(0);
        for (uint32_t i = 0; i < b.n; ++i) {
            Bounds bd; updateBounds(b.tr[i], bd);
            flecs::entity e = makeChild(stage, groups[b.parent[i]]);
            e.set<Transform>(b.tr[i]).set<Bounds>(bd).set<StrokeRef>({i, 0});
            if (b.flags[i] & Board::kVel) e.set<Velocity>({r.unit(), r.unit()});
            if (b.flags[i] & Board::kMass) e.set<Mass>({0.5f + r.unit()});
            forEachExtra(b.combo[i], [&](auto N) { e.set<Extra<decltype(N)::value>>({float(N)}); });
            elems[i] = e;
        }
        if (!immediate) stage.merge();
        for (uint32_t i = 0; i < b.n; ++i) { elems[i] = flecs::entity(world, elems[i].id()); mapDense(elems[i], i); }
        qA = world.query_builder<Transform, const Velocity>().cached().build();
        qB = world.query_builder<const Transform, Bounds>().cached().build();
        qC = world.query_builder<Transform, const Velocity, const Mass>().cached().build();
        qChildren = world.query_builder<>().with(flecs::ChildOf, "$parent").with<const Transform>().build();
        qSnap = world.query_builder<const Transform, const Bounds, const StrokeRef>().cached().build();
        qRead = world.query_builder<const Transform>().cached().detect_changes().build();
        obs = world.observer<const Transform>().event(flecs::OnSet).each([this](flecs::entity e, const Transform&) {
            size_t i = size_t(uint32_t(e.id()));
            if (i >= dirty.size()) dirty.resize(i + 1024, 0);
            if (!dirty[i]) { dirty[i] = 1; dirtyList.push_back(e.id()); }
        });
        obs.disable();
        world.observer<Velocity>().event<HitEvent>().each([](flecs::iter& it, size_t, Velocity& v) {
            v.vx += it.param<HitEvent>()->impulse;
        });
        created.resize(cfg.batch);
    }

    void sysVelocity() { qA.each([](Transform& t, const Velocity& v) { t.x += v.vx * kDt; t.y += v.vy * kDt; }); }
    void passAll() { qB.each([](const Transform& t, Bounds& b) { updateBounds(t, b); }); }
    void query3() { qC.each([](Transform& t, const Velocity& v, const Mass& m) { t.x += v.vx * m.inv * kDt; }); }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) elems[ids[i]].set<Highlight>({1, 1, 0, 1});
        for (uint32_t i = 0; i < k; ++i) elems[ids[i]].remove<Highlight>();
    }
    void attachOne(uint32_t id) { elems[id].set<Highlight>({1, 1, 0, 1}); }
    void detachOne(uint32_t id) { elems[id].remove<Highlight>(); }
    void createDestroy(uint32_t k, Rng& r) {
        flecs::world stage = world.get_stage(0);
        for (uint32_t i = 0; i < k; ++i) {
            Transform t = makeTransform(r); Bounds b; updateBounds(t, b);
            created[i] = makeChild(stage, groups[i % cfg.groups]).set<Transform>(t).set<Bounds>(b).set<StrokeRef>({i, 0});
        }
        stage.merge();
        for (uint32_t i = 0; i < k; ++i) created[i].destruct();
        stage.merge();
    }
    template <class St> void extraPerFrame(St& st, bool rec) {
        {
            Timer t;
            for (uint32_t i = 0; i < cfg.batch; ++i) {
                Transform tr = makeTransform(rng); Bounds b; updateBounds(tr, b);
                created[i] = makeChild(groups[i % cfg.groups]).set<Transform>(tr).set<Bounds>(b).set<StrokeRef>({i, 0});
            }
            for (uint32_t i = 0; i < cfg.batch; ++i) created[i].destruct();
            if (rec) st.add("e_create_destroy_10k_immediate", t.us());
        }
        {
            qRead.run([](flecs::iter& it) { while (it.next()) {} });
            Bytes out;
            out.reserve(size_t(elems.size()) * 32);
            Timer t;
            for (uint32_t i = 0; i < cfg.batch; ++i) {
                flecs::entity e = elems[rng.below(uint32_t(elems.size()))];
                Transform tr = e.get<Transform>(); tr.x += 1; e.set<Transform>(tr);
            }
            qRead.run([&](flecs::iter& it) {
                while (it.next()) {
                    if (!it.changed()) continue;
                    auto tr = it.field<const Transform>(0);
                    for (auto i : it) out.putDelta(dense(it.entity(i).id()), tr[i]);
                }
            });
            if (rec) { st.add("i_delta_via_table_change_detection", t.us()); tableRows = double(out.size / 28); }
        }
    }
    float childrenSum(uint32_t g) {
        float s = 0;
        qChildren.set_var("parent", groups[g]).run([&](flecs::iter& it) {
            while (it.next()) { auto t = it.field<const Transform>(1); for (auto i : it) s += t[i].x; }
        });
        return s;
    }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) { for (uint32_t i = 0; i < k; ++i) setParent(elems[ids[i]], groups[gs[i]]); }
    float randomRead(const uint32_t* ids, uint32_t k) { float s = 0; for (uint32_t i = 0; i < k; ++i) s += elems[ids[i]].get<Transform>().x; return s; }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) { Transform& t = elems[ids[i]].get_mut<Transform>(); moveStep(t); g.move(ids[i], t.x, t.y); }
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        obs.enable();
        for (uint32_t i = 0; i < k; ++i) { flecs::entity e = elems[ids[i]]; Transform t = e.get<Transform>(); t.x += 1; e.set<Transform>(t); }
        obs.disable();
    }
    void collectDelta(Bytes& out) {
        for (flecs::entity_t id : dirtyList) { out.putDelta(dense(id), world.entity(id).get<Transform>()); dirty[size_t(uint32_t(id))] = 0; }
        dirtyList.clear();
    }
    void snapshot(Bytes& out) {
        qSnap.run([&](flecs::iter& it) {
            while (it.next()) {
                auto t = it.field<const Transform>(0); auto b = it.field<const Bounds>(1); auto s = it.field<const StrokeRef>(2);
                for (auto i : it) out.putSnap(dense(it.entity(i).id()), t[i], b[i], s[i]);
            }
        });
    }
    void rtRegister() {
        ecs_component_desc_t cd = {};
        cd.entity = world.entity("RSpin");
        cd.type.size = sizeof(Spin);
        cd.type.alignment = alignof(Spin);
        rspin = ecs_component_init(world, &cd);
    }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        Spin s{1, 0};
        for (uint32_t i = 0; i < k; ++i) ecs_set_id(world, elems[ids[i]], rspin, sizeof s, &s);
        ecs_query_desc_t qd = {};
        qd.terms[0].id = rspin;
        qd.cache_kind = EcsQueryCacheAuto;
        qR = ecs_query_init(world, &qd);
    }
    void rtIter() {
        ecs_iter_t it = ecs_query_iter(world, qR);
        while (ecs_query_next(&it)) {
            auto* p = static_cast<std::byte*>(ecs_field_w_size(&it, sizeof(Spin), 0));
            for (int i = 0; i < it.count; ++i) spinStep(p + size_t(i) * sizeof(Spin));
        }
    }
    void ctRegister() { world.component<Spin>(); }
    void ctAttach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) elems[ids[i]].set<Spin>({1, 0});
        qSpin = world.query_builder<Spin>().cached().build();
    }
    void ctIter() { qSpin.each([](Spin& s) { s.phase += s.omega * kDt; }); }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            HitEvent ev{imp[i]};
            world.event<HitEvent>().id<Velocity>().entity(elems[targets[i]]).ctx(ev).emit();
        }
    }
    void passAllParallel(ThreadPool&, int threads) {
        if (!mtSys) mtSys = world.system<const Transform, Bounds>().multi_threaded().each([](const Transform& t, Bounds& b) { updateBounds(t, b); });
        if (threads != mtThreads) { world.set_threads(threads); mtThreads = threads; }
        world.progress();
    }
    void buildTree(const Tree& t) {
        treeNodes.resize(t.n);
        flecs::world stage = world.get_stage(0);
        for (uint32_t i = 0; i < t.n; ++i) {
            flecs::entity e = t.parent[i] < 0 ? stage.entity() : makeChild(stage, treeNodes[t.parent[i]]);
            e.set<LocalT>({t.local[i]}).set<WorldT>({});
            treeNodes[i] = e;
        }
        stage.merge();
        for (auto& e : treeNodes) e = flecs::entity(world, e.id());
        qProp = world.query_builder<const LocalT, const WorldT*, WorldT>().term_at(1).parent().cascade().cached().build();
    }
    void propagate() {
        qProp.each([](const LocalT& l, const WorldT* p, WorldT& w) { if (p) compose(p->t, l.t, w.t); else w.t = l.t; });
    }
    float worldX(uint32_t i) { return treeNodes[i].get<WorldT>().t.x; }
};

