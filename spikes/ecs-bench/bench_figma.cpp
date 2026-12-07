// Figma-style property store used as the live runtime store: map<id, map<property, value>>.
// Writes can append ops (the replication log); optional properties get an id index so queries need not scan.

#include "harness.hpp"

#include <unordered_map>

struct Value { alignas(8) std::byte bytes[24]; };

enum Prop : uint16_t { pTransform = 1, pBounds, pStroke, pParent, pVelocity, pMass, pHighlight, pSpin, pRuntime, pLocal, pWorld, pExtra0 = 100 };

inline bool indexed(uint16_t p) { return p == pVelocity || p == pMass || p == pHighlight || p == pSpin || p == pRuntime || p >= pExtra0; }

using Object = std::unordered_map<uint16_t, Value>;

struct IdSet {
    std::vector<uint32_t> ids;
    std::unordered_map<uint32_t, uint32_t> pos;
    void add(uint32_t id) { pos[id] = uint32_t(ids.size()); ids.push_back(id); }
    void remove(uint32_t id) {
        auto it = pos.find(id);
        uint32_t i = it->second, last = ids.back();
        ids[i] = last; pos[last] = i; ids.pop_back(); pos.erase(id);
    }
};

struct Op { uint32_t id; uint16_t prop; Value v; };
struct Event { uint32_t target; float impulse; };

template <class T> inline T getv(const Object& o, uint16_t p) { T v; std::memcpy(&v, o.find(p)->second.bytes, sizeof(T)); return v; }

struct Store {
    const Config& cfg;
    std::unordered_map<uint32_t, Object> objs;
    std::unordered_map<uint16_t, IdSet> index;
    std::unordered_map<uint32_t, std::vector<uint32_t>> children;
    std::vector<Op> ops;
    bool logging = false;
    uint32_t nextId = 0;
    std::vector<uint32_t> allIds, created, roots;
    std::vector<Event> queue;
    std::vector<std::function<void(uint32_t, float)>> handlers;
    static constexpr uint32_t kGroupBase = 0x80000000u, kTreeBase = 0x40000000u;

    explicit Store(const Config& c) : cfg(c) {}
    std::string name() const { return "figma_store"; }
    std::string info() const { return "optional properties indexed; a_scan_without_index reported separately"; }

    template <class T> void set(uint32_t id, uint16_t p, const T& v) {
        Object& o = objs[id];
        auto [it, inserted] = o.try_emplace(p);
        std::memcpy(it->second.bytes, &v, sizeof(T));
        if (inserted && indexed(p)) index[p].add(id);
        if (logging) ops.push_back({id, p, it->second});
    }
    template <class T> void setIn(Object& o, uint16_t p, const T& v) { std::memcpy(o.find(p)->second.bytes, &v, sizeof(T)); }
    void erase(uint32_t id, uint16_t p) { objs[id].erase(p); if (indexed(p)) index[p].remove(id); }
    void link(uint32_t id, uint32_t parent) { set(id, pParent, parent); children[parent].push_back(id); }
    void unlink(uint32_t id) {
        uint32_t parent = getv<uint32_t>(objs.find(id)->second, pParent);
        auto& c = children[parent];
        auto it = std::find(c.begin(), c.end(), id);
        *it = c.back(); c.pop_back();
    }
    void createElement(uint32_t id, const Transform& t, uint32_t parent) {
        Bounds b; updateBounds(t, b);
        set(id, pTransform, t); set(id, pBounds, b); set(id, pStroke, StrokeRef{id, 0});
        link(id, parent);
    }

    void build(const Board& b) {
        objs.reserve(b.n + 2 * cfg.batch);
        for (uint32_t g = 0; g < b.groups; ++g) objs[kGroupBase + g];
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) {
            createElement(i, b.tr[i], kGroupBase + b.parent[i]);
            if (b.flags[i] & Board::kVel) set(i, pVelocity, Velocity{r.unit(), r.unit()});
            if (b.flags[i] & Board::kMass) set(i, pMass, Mass{0.5f + r.unit()});
            forEachExtra(b.combo[i], [&](auto N) { set(i, uint16_t(pExtra0 + N), float(N)); });
            allIds.push_back(i);
        }
        nextId = b.n;
        handlers.push_back([this](uint32_t id, float imp) {
            Object& o = objs.find(id)->second;
            Velocity v = getv<Velocity>(o, pVelocity); v.vx += imp; setIn(o, pVelocity, v);
        });
        created.resize(cfg.batch);
    }

    void sysVelocity() {
        for (uint32_t id : index[pVelocity].ids) {
            Object& o = objs.find(id)->second;
            Velocity v = getv<Velocity>(o, pVelocity);
            Transform t = getv<Transform>(o, pTransform);
            t.x += v.vx * kDt; t.y += v.vy * kDt;
            setIn(o, pTransform, t);
        }
    }
    template <class St> void extraPerFrame(St& st, bool rec) {
        Timer t;
        for (auto& [id, o] : objs) {
            auto vit = o.find(pVelocity);
            if (vit == o.end()) continue;
            Velocity v; std::memcpy(&v, vit->second.bytes, sizeof v);
            Transform tr = getv<Transform>(o, pTransform);
            tr.x += v.vx * kDt; tr.y += v.vy * kDt;
            setIn(o, pTransform, tr);
        }
        if (rec) st.add("a_scan_without_index", t.us());
    }
    void passAll() {
        for (auto& [id, o] : objs) {
            auto tit = o.find(pTransform);
            if (tit == o.end()) continue;
            Transform t; std::memcpy(&t, tit->second.bytes, sizeof t);
            Bounds b; updateBounds(t, b);
            setIn(o, pBounds, b);
        }
    }
    void query3() {
        for (uint32_t id : index[pMass].ids) {
            Object& o = objs.find(id)->second;
            auto vit = o.find(pVelocity);
            if (vit == o.end()) continue;
            Velocity v; std::memcpy(&v, vit->second.bytes, sizeof v);
            Transform t = getv<Transform>(o, pTransform);
            t.x += v.vx * getv<Mass>(o, pMass).inv * kDt;
            setIn(o, pTransform, t);
        }
    }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) set(ids[i], pHighlight, Highlight{1, 1, 0, 1});
        for (uint32_t i = 0; i < k; ++i) erase(ids[i], pHighlight);
    }
    void attachOne(uint32_t id) { set(id, pHighlight, Highlight{1, 1, 0, 1}); }
    void detachOne(uint32_t id) { erase(id, pHighlight); }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) { created[i] = nextId++; createElement(created[i], makeTransform(r), kGroupBase + i % cfg.groups); }
        for (uint32_t i = 0; i < k; ++i) { unlink(created[i]); objs.erase(created[i]); }
    }
    float childrenSum(uint32_t g) {
        float s = 0;
        for (uint32_t c : children[kGroupBase + g]) s += getv<Transform>(objs.find(c)->second, pTransform).x;
        return s;
    }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            unlink(ids[i]);
            uint32_t p = kGroupBase + gs[i];
            setIn(objs.find(ids[i])->second, pParent, p);
            children[p].push_back(ids[i]);
        }
    }
    float randomRead(const uint32_t* ids, uint32_t k) {
        float s = 0;
        for (uint32_t i = 0; i < k; ++i) s += getv<Transform>(objs.find(ids[i])->second, pTransform).x;
        return s;
    }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) {
            Object& o = objs.find(ids[i])->second;
            Transform t = getv<Transform>(o, pTransform);
            moveStep(t); setIn(o, pTransform, t);
            g.move(ids[i], t.x, t.y);
        }
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        logging = true;
        for (uint32_t i = 0; i < k; ++i) {
            Transform t = getv<Transform>(objs.find(ids[i])->second, pTransform);
            t.x += 1;
            set(ids[i], pTransform, t);
        }
        logging = false;
    }
    void collectDelta(Bytes& out) {
        for (const Op& op : ops) { Transform t; std::memcpy(&t, op.v.bytes, sizeof t); out.putDelta(op.id, t); }
        ops.clear();
    }
    void snapshot(Bytes& out) {
        for (auto& [id, o] : objs) {
            auto tit = o.find(pTransform);
            if (tit == o.end()) continue;
            Transform t; std::memcpy(&t, tit->second.bytes, sizeof t);
            out.putSnap(id, t, getv<Bounds>(o, pBounds), getv<StrokeRef>(o, pStroke));
        }
    }
    void rtRegister() {}
    void rtAttach(const uint32_t* ids, uint32_t k) { for (uint32_t i = 0; i < k; ++i) set(ids[i], pRuntime, Spin{1, 0}); }
    void rtIter() {
        for (uint32_t id : index[pRuntime].ids) spinStep(objs.find(id)->second.find(pRuntime)->second.bytes);
    }
    void ctRegister() {}
    void ctAttach(const uint32_t* ids, uint32_t k) { for (uint32_t i = 0; i < k; ++i) set(ids[i], pSpin, Spin{1, 0}); }
    void ctIter() {
        for (uint32_t id : index[pSpin].ids) {
            Object& o = objs.find(id)->second;
            Spin s = getv<Spin>(o, pSpin); s.phase += s.omega * kDt; setIn(o, pSpin, s);
        }
    }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) {
        queue.clear();
        for (uint32_t i = 0; i < k; ++i) queue.push_back({targets[i], imp[i]});
        for (const Event& e : queue) for (auto& h : handlers) h(e.target, e.impulse);
    }
    void passAllParallel(ThreadPool& pool, int threads) {
        size_t n = allIds.size();
        pool.run(threads, [&](int i, int k) {
            auto [b, e] = splitRange(n, i, k);
            for (size_t j = b; j < e; ++j) {
                Object& o = objs.find(allIds[j])->second;
                Bounds bd; updateBounds(getv<Transform>(o, pTransform), bd);
                setIn(o, pBounds, bd);
            }
        });
    }
    void buildTree(const Tree& t) {
        objs.reserve(t.n);
        for (uint32_t i = 0; i < t.n; ++i) {
            uint32_t id = kTreeBase + i;
            set(id, pLocal, t.local[i]); set(id, pWorld, Transform{});
            if (t.parent[i] < 0) roots.push_back(id); else link(id, kTreeBase + uint32_t(t.parent[i]));
        }
    }
    void propagateFrom(uint32_t id, const Transform* p) {
        Object& o = objs.find(id)->second;
        Transform l = getv<Transform>(o, pLocal), w;
        if (p) compose(*p, l, w); else w = l;
        setIn(o, pWorld, w);
        auto it = children.find(id);
        if (it != children.end()) for (uint32_t c : it->second) propagateFrom(c, &w);
    }
    void propagate() { for (uint32_t r : roots) propagateFrom(r, nullptr); }
    float worldX(uint32_t i) { return getv<Transform>(objs.find(kTreeBase + i)->second, pWorld).x; }
};

int main(int argc, char** argv) { return runBench<Store>(argc, argv); }
