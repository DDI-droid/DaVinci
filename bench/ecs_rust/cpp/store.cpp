// DaVinci's store with bench/ecs/store_adapter.hpp as it is, plus the checks. --variant handles reaches elements by handle.
#include "store_adapter.hpp"

#include "checked.hpp"

struct ById : V1Store {
    using V1Store::V1Store;
    static constexpr bool kOwnQueries = true;

    Transform transform(uint32_t i) { return *at<Transform>(id(i), cT); }
    Bounds bounds(uint32_t i) { return *at<Bounds>(id(i), cB); }
    std::optional<Velocity> velocity(uint32_t i) {
        const Velocity* v = at<Velocity>(id(i), cV);
        return v ? std::optional(*v) : std::nullopt;
    }
    bool highlighted(uint32_t i) { return at<Highlight>(id(i), cHL) != nullptr; }
    std::optional<Spin> spin(uint32_t i, bool runtime) {
        const Spin* v = at<Spin>(id(i), runtime ? cRSpin : cSpin);
        return v ? std::optional(*v) : std::nullopt;
    }
    template <class F> void eachChild(uint32_t g, F&& f) {
        for (Id c : s->kids(id(g))) f(idx(c));
    }
};

// The same calls with the slot known, so none goes through the id table: what a caller with a kept Handle pays,
// and what a library whose id holds an index pays always. Only what looks an element up differs from ById.
struct ByHandle : ById {
    using ById::ById;
    using Handle = dv::Handle;
    std::vector<Handle> made;

    std::string name() const { return "davinci_store_handles"; }
    // A fresh world gives the first ids the first runs of slots, in order.
    static Handle handle(uint32_t i) { return {id(i), dv::kRunSlots + i + 1}; }
    template <class T> T* of(Handle h, TypeId t) { return static_cast<T*>(s->get(h, t)); }
    void slotsAreInOrder(uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) DV_CHECK(s->slot_of(id(i)) == handle(i).slot, "handles: element %u isn't in slot %u", i, handle(i).slot);
    }

    void build(const Board& b) {
        ById::build(b);
        slotsAreInOrder(b.n);
        made.resize(cfg.batch);
    }
    void attachDetach(const uint32_t* ids, uint32_t k) {
        Highlight h{1, 1, 0, 1};
        for (uint32_t i = 0; i < k; ++i) s->add(handle(ids[i]), cHL, &h);
        for (uint32_t i = 0; i < k; ++i) s->remove(handle(ids[i]), cHL);
        dropLog();
    }
    void attachOne(uint32_t i) {
        Highlight h{1, 1, 0, 1};
        s->add(handle(i), cHL, &h);
    }
    void detachOne(uint32_t i) {
        s->remove(handle(i), cHL);
        dropLog();
    }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) {
            Handle e = s->handle(s->create_in(tTBS, id(i % cfg.groups)));
            Transform tr = makeTransform(r);
            *of<Transform>(e, cT) = tr;
            updateBounds(tr, *of<Bounds>(e, cB));
            *of<StrokeRef>(e, cS) = {0, 0};
            made[i] = e;
        }
        for (uint32_t i = 0; i < k; ++i) s->destroy(made[i]);
        dropLog();
    }
    float childrenSum(uint32_t g) {
        float sum = 0;
        for (Handle c : s->kids(handle(g))) sum += of<Transform>(c, cT)->x;
        return sum;
    }
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) s->set_parent(handle(ids[i]), handle(gs[i]));
        dropLog();
    }
    float randomRead(const uint32_t* ids, uint32_t k) {
        float sum = 0;
        for (uint32_t i = 0; i < k; ++i) sum += of<Transform>(handle(ids[i]), cT)->x;
        return sum;
    }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) {
            Handle e = handle(ids[i]);
            moveStep(*of<Transform>(e, cT));
            s->mark(e, cT);
        }
        s->drain_changes([&](Id e, TypeId t, const void* v) {
            if (t != cT) return;
            auto* tr = static_cast<const Transform*>(v);
            g.move(idx(e), tr->x, tr->y);
        });
    }
    void trackedWrite(const uint32_t* ids, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            Handle e = handle(ids[i]);
            of<Transform>(e, cT)->x += 1;
            s->mark(e, cT);
        }
    }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        Spin sp{1, 0};
        for (uint32_t i = 0; i < k; ++i) s->add(handle(ids[i]), cRSpin, &sp);
    }
    void ctAttach(const uint32_t* ids, uint32_t k) {
        Spin sp{1, 0};
        for (uint32_t i = 0; i < k; ++i) s->add(handle(ids[i]), cSpin, &sp);
    }

    void buildTree(const Tree& t) {
        ById::buildTree(t);
        slotsAreInOrder(t.n);
    }
    // The parent's slot stands with the row, so the id table isn't asked.
    void propagate() {
        for (uint32_t ti : tablesWith({cL, cW})) {
            const LocalT* l = col<LocalT>(ti, cL);
            WorldT* wt = col<WorldT>(ti, cW);
            const dv::Table& tb = s->tables[ti];
            for (uint32_t r = 0; r < tb.rows; ++r) {
                uint32_t p = tb.links[r].parent;
                if (!p) wt[r].t = l[r].t;
                else compose(static_cast<const WorldT*>(s->get_at(p, cW))->t, l[r].t, wt[r].t);
            }
        }
    }
};

int main(int argc, char** argv) {
    if (parseArgs(argc, argv).variant == "handles") return runBench<Checked<ByHandle>>(argc, argv);
    return runBench<Checked<ById>>(argc, argv);
}
