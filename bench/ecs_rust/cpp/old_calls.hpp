// The store called as the benchmark called it before any work on its speed (RUST-ECS-BENCH), so that a row which got faster
// because it is called differently can be told from one where the store got faster.
#pragma once
#include "store_adapter.hpp"

struct OldCalls : V1Store {
    using V1Store::V1Store;

    // An element is made empty in its table, its components written where they stand, and its parent set at the end.
    void build(const Board& b) {
        registerBase();
        size_t counts[4] = {0, 0, 0, 0};
        auto kind = [&](uint32_t i) { return (b.flags[i] & Board::kVel ? 1 : 0) | (b.flags[i] & Board::kMass ? 2 : 0); };
        for (uint32_t i = 0; i < b.n; ++i) counts[kind(i)]++;
        uint32_t tab[4];
        for (int k = 0; k < 4; ++k) {
            std::vector<TypeId> ts{cT, cB, cS};
            if (k & 1) ts.push_back(cV);
            if (k & 2) ts.push_back(cM);
            tab[k] = table(ts);
            reserve(tab[k], counts[k] + (k == 0 ? cfg.batch : 0));
        }
        tTBS = tab[0];
        Rng r(3);
        for (uint32_t i = 0; i < b.n; ++i) {
            const int k = kind(i);
            Id e = s->create_in(tab[k]);
            *at<Transform>(e, cT) = b.tr[i];
            updateBounds(b.tr[i], *at<Bounds>(e, cB));
            *at<StrokeRef>(e, cS) = {i, 0};
            if (k & 1) *at<Velocity>(e, cV) = {r.unit(), r.unit()};
            if (k & 2) at<Mass>(e, cM)->inv = 0.5f + r.unit();
            forEachExtra(b.combo[i], [&](auto N) {
                float v = float(N);
                s->add(e, cX[N], &v);
            });
        }
        for (uint32_t i = 0; i < b.n; ++i) s->set_parent(id(i), id(b.parent[i]));
        dropLog();
        s->drain_changes([](Id, TypeId, const void*) {});
        world->on<BenchEvent>([this](dv::World&, Id, const BenchEvent& e) {
            if (auto* v = at<Velocity>(e.target, cV)) v->vx += e.impulse;
        });
        created.resize(cfg.batch);
        velTables = tablesWith({cT, cV});
        passTables = tablesWith({cT, cB});
        q3Tables = tablesWith({cT, cV, cM});
    }
    void createDestroy(uint32_t k, Rng& r) {
        for (uint32_t i = 0; i < k; ++i) {
            Id e = s->create_in(tTBS, id(i % cfg.groups));
            Transform tr = makeTransform(r);
            *at<Transform>(e, cT) = tr;
            updateBounds(tr, *at<Bounds>(e, cB));
            *at<StrokeRef>(e, cS) = {0, 0};
            created[i] = e;
        }
        for (uint32_t i = 0; i < k; ++i) s->destroy(created[i]);
        dropLog();
    }
    float childrenSum(uint32_t g) {
        float sum = 0;
        for (Id c : s->kids(id(g))) sum += at<Transform>(c, cT)->x;
        return sum;
    }
    float randomRead(const uint32_t* ids, uint32_t k) {
        float sum = 0;
        for (uint32_t i = 0; i < k; ++i) sum += at<Transform>(id(ids[i]), cT)->x;
        return sum;
    }
    void moveFeed(const uint32_t* ids, uint32_t k, Grid& g) {
        for (uint32_t i = 0; i < k; ++i) {
            Id e = id(ids[i]);
            moveStep(*at<Transform>(e, cT));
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
            Id e = id(ids[i]);
            at<Transform>(e, cT)->x += 1;
            s->mark(e, cT);
        }
    }
    void rtIter() {
        dv::Pool& p = s->pools[size_t(s->meta[cRSpin].pool)];
        for (uint32_t i = 0; i < p.count; ++i) spinStep(p.data + size_t(i) * p.elem);
    }
    void ctIter() {
        dv::Pool& p = s->pools[size_t(s->meta[cSpin].pool)];
        Spin* sp = reinterpret_cast<Spin*>(p.data);
        for (uint32_t i = 0; i < p.count; ++i) sp[i].phase += sp[i].omega * kDt;
    }
    void propagate() {
        for (uint32_t ti : tablesWith({cL, cW})) {
            const LocalT* l = col<LocalT>(ti, cL);
            WorldT* wt = col<WorldT>(ti, cW);
            const dv::Table& tb = s->tables[ti];
            for (uint32_t r = 0; r < tb.rows; ++r) {
                Id p = s->parent(tb.ids[r]);
                if (!p) wt[r].t = l[r].t;
                else compose(at<WorldT>(p, cW)->t, l[r].t, wt[r].t);
            }
        }
    }
};
