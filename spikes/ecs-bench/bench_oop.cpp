// Unity/Unreal-style objects: heap objects with virtual methods, child vectors, attached component objects.

#include "harness.hpp"

enum CompType : uint32_t { kVelT = 1, kMassT, kHighlightT, kSpinT, kDynamicT, kExtraT };

struct Object;

struct Component {
    uint32_t type;
    Object* owner;
    Component(uint32_t t, Object* o) : type(t), owner(o) {}
    virtual ~Component() = default;
    virtual void update(float) {}
};

struct VelocityComp;

struct Object {
    Transform t{};
    Bounds b{};
    StrokeRef s{};
    Transform world{};
    Object* parent = nullptr;
    std::vector<Object*> children;
    std::vector<std::unique_ptr<Component>> comps;
    VelocityComp* velCache = nullptr;
    uint32_t id = 0, idxInAll = 0;
    bool dirty = false;
    virtual ~Object() = default;
    virtual void updateBounds() {}
    virtual void onHit(float) {}
    virtual void updateWorld(const Transform* p) {
        if (p) compose(*p, t, world); else world = t;
        for (Object* c : children) c->updateWorld(&world);
    }
};

struct VelocityComp : Component {
    Velocity v;
    VelocityComp(Object* o, Velocity vv) : Component(kVelT, o), v(vv) {}
    void update(float dt) override { owner->t.x += v.vx * dt; owner->t.y += v.vy * dt; }
};

struct MassComp : Component {
    Mass m;
    MassComp(Object* o, Mass mm) : Component(kMassT, o), m(mm) {}
    void update(float dt) override { if (owner->velCache) owner->t.x += owner->velCache->v.vx * m.inv * dt; }
};

struct HighlightComp : Component { Highlight h; HighlightComp(Object* o, Highlight hh) : Component(kHighlightT, o), h(hh) {} };
struct SpinComp : Component {
    Spin s;
    SpinComp(Object* o, Spin ss) : Component(kSpinT, o), s(ss) {}
    void update(float dt) override { s.phase += s.omega * dt; }
};
struct ExtraComp : Component { float v; int which; ExtraComp(Object* o, int w) : Component(kExtraT, o), v(float(w)), which(w) {} };

// Runtime-defined component: a property bag whose layout is known only at runtime.
struct DynamicComp : Component {
    uint32_t runtimeType;
    std::vector<std::byte> data;
    DynamicComp(Object* o, uint32_t rt, size_t n) : Component(kDynamicT, o), runtimeType(rt), data(n) {}
};

struct StrokeObject : Object {
    void updateBounds() override { ::updateBounds(t, b); }
    void onHit(float imp) override { if (velCache) velCache->v.vx += imp; }
};

struct Store {
    const Config& cfg;
    std::vector<Object*> all, elems, groups;
    std::vector<Component*> updateList, massList;
    std::vector<SpinComp*> spinList;
    std::vector<DynamicComp*> dynList;
    std::vector<Object*> dirtyList, created, roots;
    std::vector<Object*> treeNodes;
    uint32_t rtType = 0, nextId = 0;

    explicit Store(const Config& c) : cfg(c) {}
    std::string name() const { return "oop"; }
    std::string info() const { return "heap order = creation order (a best case for this model)"; }

    Object* create(const Transform& t, Object* p) {
        auto* o = new StrokeObject();
        o->t = t; o->updateBounds(); o->id = nextId++; o->s = {o->id, 0};
        o->idxInAll = uint32_t(all.size()); all.push_back(o);
        link(o, p);
        return o;
    }
    static void link(Object* o, Object* p) { o->parent = p; p->children.push_back(o); }
    static void unlink(Object* o) {
        auto& c = o->parent->children;
        auto it = std::find(c.begin(), c.end(), o);
        *it = c.back(); c.pop_back();
    }
    void destroy(Object* o) {
        unlink(o);
        Object* last = all.back();
        all[o->idxInAll] = last; last->idxInAll = o->idxInAll; all.pop_back();
        delete o;
    }

    void build(const Board& b) {
        for (uint32_t g = 0; g < b.groups; ++g) groups.push_back(new Object());
        elems.resize(b.n);
        all.reserve(b.n + cfg.batch);
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) {
            Object* o = create(b.tr[i], groups[b.parent[i]]);
            elems[i] = o;
            if (b.flags[i] & Board::kVel) {
                auto c = std::make_unique<VelocityComp>(o, Velocity{r.unit(), r.unit()});
                o->velCache = c.get();
                updateList.push_back(c.get());
                o->comps.push_back(std::move(c));
            }
            if (b.flags[i] & Board::kMass) {
                auto c = std::make_unique<MassComp>(o, Mass{0.5f + r.unit()});
                massList.push_back(c.get());
                o->comps.push_back(std::move(c));
            }
            forEachExtra(b.combo[i], [&](auto N) { o->comps.push_back(std::make_unique<ExtraComp>(o, int(N))); });
        }
        created.resize(cfg.batch);
    }

    void sysVelocity() { for (Component* c : updateList) c->update(kDt); }
    void passAll() { for (Object* o : all) o->updateBounds(); }
    void query3() { for (Component* c : massList) c->update(kDt); }
    static void removeType(Object* o, uint32_t type) {
        auto& c = o->comps;
        for (size_t i = 0; i < c.size(); ++i)
            if (c[i]->type == type) { c[i] = std::move(c.back()); c.pop_back(); return; }
    }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) { Object* o = elems[ids[i]]; o->comps.push_back(std::make_unique<HighlightComp>(o, Highlight{1, 1, 0, 1})); }
        for (uint32_t i = 0; i < k; ++i) removeType(elems[ids[i]], kHighlightT);
    }
    void attachOne(uint32_t id) { Object* o = elems[id]; o->comps.push_back(std::make_unique<HighlightComp>(o, Highlight{1, 1, 0, 1})); }
    void detachOne(uint32_t id) { removeType(elems[id], kHighlightT); }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) created[i] = create(makeTransform(r), groups[i % cfg.groups]);
        for (uint32_t i = 0; i < k; ++i) destroy(created[i]);
    }
    float childrenSum(uint32_t g) { float s = 0; for (Object* c : groups[g]->children) s += c->t.x; return s; }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) { unlink(elems[ids[i]]); link(elems[ids[i]], groups[gs[i]]); }
    }
    float randomRead(const uint32_t* ids, uint32_t k) { float s = 0; for (uint32_t i = 0; i < k; ++i) s += elems[ids[i]]->t.x; return s; }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) { Object* o = elems[ids[i]]; moveStep(o->t); g.move(ids[i], o->t.x, o->t.y); }
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            Object* o = elems[ids[i]];
            o->t.x += 1;
            if (!o->dirty) { o->dirty = true; dirtyList.push_back(o); }
        }
    }
    void collectDelta(Bytes& out) {
        for (Object* o : dirtyList) { out.putDelta(o->id, o->t); o->dirty = false; }
        dirtyList.clear();
    }
    void snapshot(Bytes& out) { for (Object* o : all) out.putSnap(o->id, o->t, o->b, o->s); }
    void rtRegister() { rtType = 1000; }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            Object* o = elems[ids[i]];
            auto d = std::make_unique<DynamicComp>(o, rtType, sizeof(Spin));
            Spin s{1, 0};
            std::memcpy(d->data.data(), &s, sizeof s);
            dynList.push_back(d.get());
            o->comps.push_back(std::move(d));
        }
    }
    void rtIter() { for (DynamicComp* c : dynList) spinStep(c->data.data()); }
    void ctRegister() {}
    void ctAttach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            Object* o = elems[ids[i]];
            auto c = std::make_unique<SpinComp>(o, Spin{1, 0});
            spinList.push_back(c.get());
            o->comps.push_back(std::move(c));
        }
    }
    void ctIter() { for (SpinComp* c : spinList) c->update(kDt); }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) { for (uint32_t i = 0; i < k; ++i) elems[targets[i]]->onHit(imp[i]); }
    void passAllParallel(ThreadPool& pool, int threads) {
        size_t n = all.size();
        pool.run(threads, [&](int i, int k) {
            auto [b, e] = splitRange(n, i, k);
            for (size_t j = b; j < e; ++j) all[j]->updateBounds();
        });
    }
    void buildTree(const Tree& t) {
        treeNodes.resize(t.n);
        for (uint32_t i = 0; i < t.n; ++i) {
            auto* o = new StrokeObject();
            o->t = t.local[i];
            treeNodes[i] = o;
            if (t.parent[i] < 0) roots.push_back(o); else link(o, treeNodes[t.parent[i]]);
        }
    }
    void propagate() { for (Object* r : roots) r->updateWorld(nullptr); }
    float worldX(uint32_t i) { return treeNodes[i]->world.x; }
};

int main(int argc, char** argv) { return runBench<Store>(argc, argv); }
