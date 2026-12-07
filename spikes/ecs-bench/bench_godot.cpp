// Godot-style two layers: a node tree (virtual callbacks, children, signals, metadata) as the interface over
// data-oriented SoA servers (RID = index) that hold render instances and physics bodies.

#include "harness.hpp"

#include <unordered_map>

enum Notification { kEnterTree = 10, kReady = 13, kExitTree = 11, kTransformChanged = 2000 };

struct Variant { uint8_t type = 0; alignas(8) float f[4] = {}; };

struct RenderServer {
    std::vector<Transform> xf;
    std::vector<Bounds> aabb;
    std::vector<StrokeRef> sref;
    std::vector<uint8_t> live;
    std::vector<uint32_t> freeRids;
    uint32_t create() {
        uint32_t rid;
        if (!freeRids.empty()) { rid = freeRids.back(); freeRids.pop_back(); }
        else { rid = uint32_t(xf.size()); xf.emplace_back(); aabb.emplace_back(); sref.emplace_back(); live.push_back(0); }
        live[rid] = 1;
        return rid;
    }
    void free(uint32_t rid) { live[rid] = 0; freeRids.push_back(rid); }
};

struct RigidBodyNode;

struct PhysicsServer {
    std::vector<Transform> xf;
    std::vector<Velocity> vel;
    std::vector<Mass> mass;
    std::vector<uint8_t> flags;
    std::vector<RigidBodyNode*> owner;
};

RenderServer RS;
PhysicsServer PS;

struct Node {
    Node* parent = nullptr;
    std::vector<Node*> children;
    uint64_t objectId = 0;
    struct Connection { uint32_t signal; std::function<void(float)> fn; };
    std::vector<Connection> signals;
    std::unique_ptr<std::unordered_map<uint32_t, Variant>> meta;
    virtual ~Node() = default;
    virtual void _notification(int) {}
    virtual void _process(float) {}
    virtual void propagateGlobal(const Transform*) { for (Node* c : children) c->propagateGlobal(nullptr); }
    void add_child(Node* c) { c->parent = this; children.push_back(c); c->_notification(kEnterTree); c->_notification(kReady); }
    void remove_child(Node* c) {
        auto it = std::find(children.begin(), children.end(), c);
        children.erase(it);
        c->_notification(kExitTree);
        c->parent = nullptr;
    }
    void emit_signal(uint32_t sig, float arg) { for (auto& c : signals) if (c.signal == sig) c.fn(arg); }
    void set_meta(uint32_t key, const Variant& v) {
        if (!meta) meta = std::make_unique<std::unordered_map<uint32_t, Variant>>();
        (*meta)[key] = v;
    }
};

struct Node2D : Node {
    Transform local{}, global{};
    uint32_t canvasRid = 0;
    bool dirty = false;
    void set_transform(const Transform& t) { local = t; RS.xf[canvasRid] = t; _notification(kTransformChanged); }
    void _process(float) override { RS.xf[canvasRid] = local; updateBounds(local, RS.aabb[canvasRid]); }
    void propagateGlobal(const Transform* p) override {
        if (p) compose(*p, local, global); else global = local;
        RS.xf[canvasRid] = global;
        for (Node* c : children) c->propagateGlobal(&global);
    }
};

struct StrokeNode : Node2D {};

struct RigidBodyNode : Node2D {
    uint32_t bodyRid = 0;
    void bodyStateChanged(const Transform& t) { local = t; RS.xf[canvasRid] = t; }
};

struct HighlightNode : Node { Highlight h{1, 1, 0, 1}; };
struct SpinNode : Node {
    Spin s{1, 0};
    void _process(float dt) override { s.phase += s.omega * dt; }
};

struct Store {
    const Config& cfg;
    std::vector<Node*> groups;
    std::vector<Node2D*> elems;
    std::vector<std::pair<Node*, uint32_t>> objectDB;
    std::vector<Node2D*> dirtyList;
    std::vector<Node2D*> created, metaNodes;
    std::vector<SpinNode*> spinNodes;
    std::vector<Node2D*> treeNodes, roots;
    uint32_t hitSignal = 1, spinMetaKey = 0;

    explicit Store(const Config& c) : cfg(c) {}
    std::string name() const { return "godot_model"; }
    std::string info() const { return "b = RenderingServer SoA pass; b_via_node_tree reported separately"; }

    void registerObject(Node* n) { n->objectId = objectDB.size(); objectDB.emplace_back(n, uint32_t(n->objectId * 2654435761u)); }
    Node* getInstance(uint64_t id) { auto& e = objectDB[id]; return e.second == uint32_t(id * 2654435761u) ? e.first : nullptr; }

    Node2D* makeStroke(const Transform& t, Node* p) {
        auto* n = new StrokeNode();
        n->canvasRid = RS.create();
        n->local = t; RS.xf[n->canvasRid] = t; updateBounds(t, RS.aabb[n->canvasRid]);
        RS.sref[n->canvasRid] = {n->canvasRid, 0};
        p->add_child(n);
        return n;
    }

    void build(const Board& b) {
        for (uint32_t g = 0; g < b.groups; ++g) groups.push_back(new Node());
        elems.resize(b.n);
        objectDB.reserve(b.n + 4096);
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) {
            Node2D* n;
            if (b.flags[i] & (Board::kVel | Board::kMass)) {
                auto* rb = new RigidBodyNode();
                rb->canvasRid = RS.create();
                rb->local = b.tr[i]; RS.xf[rb->canvasRid] = b.tr[i]; updateBounds(b.tr[i], RS.aabb[rb->canvasRid]);
                RS.sref[rb->canvasRid] = {rb->canvasRid, 0};
                rb->bodyRid = uint32_t(PS.xf.size());
                PS.xf.push_back(b.tr[i]);
                PS.vel.push_back((b.flags[i] & Board::kVel) ? Velocity{r.unit(), r.unit()} : Velocity{0, 0});
                PS.mass.push_back({(b.flags[i] & Board::kMass) ? 0.5f + r.unit() : 0.0f});
                PS.flags.push_back(b.flags[i]);
                PS.owner.push_back(rb);
                rb->signals.push_back({hitSignal, [rb](float imp) { PS.vel[rb->bodyRid].vx += imp; }});
                groups[b.parent[i]]->add_child(rb);
                n = rb;
            } else n = makeStroke(b.tr[i], groups[b.parent[i]]);
            registerObject(n);
            elems[i] = n;
            forEachExtra(b.combo[i], [&](auto N) { Variant v; v.f[0] = float(N); n->set_meta(100 + uint32_t(N), v); });
        }
        created.resize(cfg.batch);
    }

    void sysVelocity() {
        size_t nb = PS.xf.size();
        for (size_t i = 0; i < nb; ++i) {
            if (!(PS.flags[i] & Board::kVel)) continue;
            PS.xf[i].x += PS.vel[i].vx * kDt; PS.xf[i].y += PS.vel[i].vy * kDt;
        }
        for (size_t i = 0; i < nb; ++i) if (PS.flags[i] & Board::kVel) PS.owner[i]->bodyStateChanged(PS.xf[i]);
    }
    void passAll() {
        size_t n = RS.xf.size();
        for (size_t i = 0; i < n; ++i) updateBounds(RS.xf[i], RS.aabb[i]);
    }
    template <class St> void extraPerFrame(St& st, bool rec) {
        Timer t;
        for (Node2D* n : elems) n->_process(kDt);
        if (rec) st.add("b_via_node_tree", t.us());
    }
    void query3() {
        size_t nb = PS.xf.size();
        for (size_t i = 0; i < nb; ++i) {
            if ((PS.flags[i] & (Board::kVel | Board::kMass)) != (Board::kVel | Board::kMass)) continue;
            PS.xf[i].x += PS.vel[i].vx * PS.mass[i].inv * kDt;
        }
    }
    static void detachHighlight(Node* n) {
        for (Node* c : n->children)
            if (auto* h = dynamic_cast<HighlightNode*>(c)) { n->remove_child(h); delete h; return; }
    }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) elems[ids[i]]->add_child(new HighlightNode());
        for (uint32_t i = 0; i < k; ++i) detachHighlight(elems[ids[i]]);
    }
    void attachOne(uint32_t id) { elems[id]->add_child(new HighlightNode()); }
    void detachOne(uint32_t id) { detachHighlight(elems[id]); }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) { created[i] = makeStroke(makeTransform(r), groups[i % cfg.groups]); registerObject(created[i]); }
        for (uint32_t i = 0; i < k; ++i) {
            Node2D* n = created[i];
            n->parent->remove_child(n);
            RS.free(n->canvasRid);
            objectDB[n->objectId].first = nullptr;
            delete n;
        }
        objectDB.resize(objectDB.size() - k);
    }
    float childrenSum(uint32_t g) { float s = 0; for (Node* c : groups[g]->children) s += static_cast<Node2D*>(c)->local.x; return s; }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) { Node2D* n = elems[ids[i]]; n->parent->remove_child(n); groups[gs[i]]->add_child(n); }
    }
    float randomRead(const uint32_t* ids, uint32_t k) {
        float s = 0;
        for (uint32_t i = 0; i < k; ++i) s += static_cast<Node2D*>(getInstance(elems[ids[i]]->objectId))->local.x;
        return s;
    }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) {
            Node2D* n = elems[ids[i]];
            Transform t = n->local; moveStep(t); n->set_transform(t);
            g.move(ids[i], n->local.x, n->local.y);
        }
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            Node2D* n = elems[ids[i]];
            Transform t = n->local; t.x += 1; n->set_transform(t);
            if (!n->dirty) { n->dirty = true; dirtyList.push_back(n); }
        }
    }
    void collectDelta(Bytes& out) {
        for (Node2D* n : dirtyList) { out.putDelta(uint32_t(n->objectId), n->local); n->dirty = false; }
        dirtyList.clear();
    }
    void snapshot(Bytes& out) {
        for (Node2D* n : elems) out.putSnap(uint32_t(n->objectId), n->local, RS.aabb[n->canvasRid], RS.sref[n->canvasRid]);
    }
    void rtRegister() { spinMetaKey = 5000; }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            Variant v; v.type = 7; v.f[0] = 1; v.f[1] = 0;
            elems[ids[i]]->set_meta(spinMetaKey, v);
            metaNodes.push_back(elems[ids[i]]);
        }
    }
    void rtIter() {
        for (Node2D* n : metaNodes) {
            Variant& v = n->meta->find(spinMetaKey)->second;
            v.f[1] += v.f[0] * kDt;
        }
    }
    void ctRegister() {}
    void ctAttach(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) { auto* s = new SpinNode(); elems[ids[i]]->add_child(s); spinNodes.push_back(s); }
    }
    void ctIter() { for (SpinNode* s : spinNodes) s->_process(kDt); }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) getInstance(elems[targets[i]]->objectId)->emit_signal(hitSignal, imp[i]);
    }
    void passAllParallel(ThreadPool& pool, int threads) {
        size_t n = RS.xf.size();
        pool.run(threads, [&](int i, int k) {
            auto [b, e] = splitRange(n, i, k);
            for (size_t j = b; j < e; ++j) updateBounds(RS.xf[j], RS.aabb[j]);
        });
    }
    void buildTree(const Tree& t) {
        treeNodes.resize(t.n);
        for (uint32_t i = 0; i < t.n; ++i) {
            auto* n = new StrokeNode();
            n->canvasRid = RS.create();
            n->local = t.local[i];
            treeNodes[i] = n;
            if (t.parent[i] < 0) roots.push_back(n); else treeNodes[t.parent[i]]->add_child(n);
        }
    }
    void propagate() { for (Node2D* r : roots) r->propagateGlobal(nullptr); }
    float worldX(uint32_t i) { return treeNodes[i]->global.x; }
};

int main(int argc, char** argv) { return runBench<Store>(argc, argv); }
