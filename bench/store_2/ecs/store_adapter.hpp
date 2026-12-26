#pragma once
// The v1 store's adapter for the shared harness.
#include <array>

#include "davinci/world.hpp"
#include "harness.hpp"

using dv::Id;
using dv::Storage;
using dv::TypeId;

struct BenchEvent {
    Id target;
    float impulse;
};
DV_FIELDS(BenchEvent, target, impulse)
DV_FIELDS(Transform, x, y, z, rot, sx, sy)
DV_FIELDS(Bounds, minx, miny, maxx, maxy)
DV_FIELDS(StrokeRef, stroke, style)
DV_FIELDS(Velocity, vx, vy)
DV_FIELDS(Mass, inv)
DV_FIELDS(Highlight, r, g, b, a)
DV_FIELDS(Spin, omega, phase)
// One entity in ten is picked, for the queries that mix a table's components with a sparse one.
struct Picked {
    uint32_t by;
};
DV_FIELDS(Picked, by)
DV_FIELDS(LocalT, t)
DV_FIELDS(WorldT, t)

struct V1Store {
    const Config& cfg;
    std::unique_ptr<dv::World> world;
    dv::Store* s;
    TypeId cT = 0, cB = 0, cS = 0, cV = 0, cM = 0, cHL = 0, cSpin = 0, cRSpin = 0, cL = 0, cW = 0, cPicked = 0;
    std::array<TypeId, kExtras> cX{};
    uint32_t tTBS = 0;
    std::vector<Id> created;
    std::vector<uint32_t> velTables, passTables, q3Tables;

    explicit V1Store(const Config& c) : cfg(c), world(dv::World::create(0, size_t(64) << 30)), s(&world->store()) {}
    std::string name() const { return "davinci_store_v1"; }
    std::string info() const {
        const dv::Table& tb = s->tables[tTBS];
        auto where = [&](const char* what, const void* at) {
            const uintptr_t from = uintptr_t(at) - uintptr_t(s->arena);
            std::printf("WHERE %s %s: %llu KB into the arena, %llu into its page\n", name().c_str(), what, (unsigned long long)(from >> 10),
                        (unsigned long long)(uintptr_t(at) % 4096));
        };
        where("ids", tb.ids);
        for (uint32_t i = 0; i < tb.ntypes; ++i) where(s->type(tb.types[i]).name.p, tb.cols[i].data);
        std::printf("WHERE %s rows %u, room for %u\n", name().c_str(), tb.rows, tb.cap);
        return "tables=" + std::to_string(s->tables.n) + " pools=" + std::to_string(s->pools.n) +
               " arena_used_mb=" + std::to_string(s->arena->used() >> 20) + " arena_heap_mb=" + std::to_string(s->arena->heap_size() >> 20);
    }

    static Id id(uint32_t i) { return Id(0, uint64_t(i) + 1); }
    static uint32_t idx(Id e) { return uint32_t(e.counter() - 1); }
    template <class T> T* at(Id e, TypeId t) { return static_cast<T*>(s->get(e, t)); }
    template <class T> TypeId reg(const char*, Storage st) { return world->component<T>(st); }
    void dropLog() { s->drain_log([](const dv::StructOp&) {}); }

    uint32_t table(std::vector<TypeId> types) {
        std::sort(types.begin(), types.end());
        return s->table_for(types.data(), uint32_t(types.size()));
    }
    void reserve(uint32_t t, size_t rows) {
        s->table_reserve(s->tables[t], uint32_t(rows));
        s->refresh_bases(t);
    }
    std::vector<uint32_t> tablesWith(std::initializer_list<TypeId> req) {
        std::vector<uint32_t> out;
        for (uint32_t ti = 1; ti < s->tables.n; ++ti) {
            bool ok = true;
            for (TypeId t : req) ok &= s->table_has(ti, t);
            if (ok) out.push_back(ti);
        }
        return out;
    }
    template <class T> T* col(uint32_t ti, TypeId t) {
        return reinterpret_cast<T*>(s->tables[ti].cols[s->col_index[size_t(ti) * s->stride + t]].data);
    }

    void registerBase() {
        cT = reg<Transform>("Transform", Storage::Table);
        cB = reg<Bounds>("Bounds", Storage::Table);
        cS = reg<StrokeRef>("StrokeRef", Storage::Table);
        cV = reg<Velocity>("Velocity", Storage::Table);
        cM = reg<Mass>("Mass", Storage::Table);
        cHL = reg<Highlight>("Highlight", Storage::Sparse);
        cSpin = reg<Spin>("Spin", Storage::Sparse);
        cPicked = reg<Picked>("Picked", Storage::Sparse);
        for (int i = 0; i < kExtras; ++i) {
            dv::TypeDesc d = dv::describe<float>("Extra" + std::to_string(i), Storage::Sparse);
            cX[size_t(i)] = world->component(d);
        }
    }

    void build(const Board& b) {
        registerBase();
        // Moves the board's data in the arena, to see what its place does.
        if (const char* shift = std::getenv("SHIFT")) s->arena->alloc(std::strtoull(shift, nullptr, 10));
        size_t counts[4] = {0, 0, 0, 0};
        for (uint32_t i = 0; i < b.n; ++i) counts[(b.flags[i] & Board::kVel ? 1 : 0) | (b.flags[i] & Board::kMass ? 2 : 0)]++;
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
            int k = (b.flags[i] & Board::kVel ? 1 : 0) | (b.flags[i] & Board::kMass ? 2 : 0);
            Id e = s->create_in(tab[k]);
            *at<Transform>(e, cT) = b.tr[i];
            updateBounds(b.tr[i], *at<Bounds>(e, cB));
            *at<StrokeRef>(e, cS) = {uint32_t(i), 0};
            if (k & 1) *at<Velocity>(e, cV) = {r.unit(), r.unit()};
            if (k & 2) *at<Mass>(e, cM) = {0.5f + r.unit()};
            forEachExtra(b.combo[i], [&](auto N) {
                float v = float(N);
                s->add(e, cX[N], &v);
            });
        }
        for (uint32_t i = 0; i < b.n; ++i) s->set_parent(id(i), id(b.parent[i]));
        for (uint32_t i = 0; i < b.n; i += 10) {
            const Picked p{i};
            s->add(id(i), cPicked, &p);
        }
        dropLog();
        s->drain_changes([](Id, TypeId, const void*) {});
        world->on<BenchEvent>([this](dv::World&, Id, const BenchEvent& e) {
            if (auto* v = at<Velocity>(e.target, cV)) v->vx += e.impulse;
        });
        created.resize(cfg.batch);
        velTables = tablesWith({cT, cV});
        passTables = tablesWith({cT, cB});
        q3Tables = tablesWith({cT, cV, cM});
        for (uint32_t ti : velTables)
            std::printf("VELOCITY table %u: %u rows, places at %llu, speeds at %llu bytes into a 16 KB page\n", ti, s->tables[ti].rows,
                        (unsigned long long)(uintptr_t(col<Transform>(ti, cT)) % 16384), (unsigned long long)(uintptr_t(col<Velocity>(ti, cV)) % 16384));
    }

#ifdef ONE_FUNCTION
    [[gnu::noinline]]
#endif
    static void moveRows(Transform* tr, const Velocity* v, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) {
            tr[i].x += v[i].vx * kDt;
            tr[i].y += v[i].vy * kDt;
        }
    }
    void sysVelocity() {
        for (uint32_t ti : velTables) moveRows(col<Transform>(ti, cT), col<Velocity>(ti, cV), s->tables[ti].rows);
    }
    void passAll() {
        for (uint32_t ti : passTables) {
            const Transform* tr = col<Transform>(ti, cT);
            Bounds* bd = col<Bounds>(ti, cB);
            for (uint32_t i = 0, n = s->tables[ti].rows; i < n; ++i) updateBounds(tr[i], bd[i]);
        }
    }
    void query3() {
        for (uint32_t ti : q3Tables) {
            Transform* tr = col<Transform>(ti, cT);
            const Velocity* v = col<Velocity>(ti, cV);
            const Mass* m = col<Mass>(ti, cM);
            queryRows(tr, v, m, s->tables[ti].rows);
        }
    }
#ifdef ONE_FUNCTION
    [[gnu::noinline]]
#endif
    static void queryRows(Transform* tr, const Velocity* v, const Mass* m, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) tr[i].x += v[i].vx * m[i].inv * kDt;
    }
    void extraPerFrame(Stats& st, bool rec) {
        auto clear = [&] { s->drain_changes([](Id, TypeId, const void*) {}); };
        {
            auto q = world->query<Transform, const Velocity>();
            Timer t;
            q.each([](Id, Transform& tr, const Velocity& v) {
                tr.x += v.vx * kDt;
                tr.y += v.vy * kDt;
            });
            if (rec) st.add("api_a_velocity_query", t.us());
            clear();
        }
        {
            auto q = world->query<const Transform, Bounds>();
            Timer t;
            q.each([](Id, const Transform& tr, Bounds& b) { updateBounds(tr, b); });
            if (rec) st.add("api_b_full_pass_query", t.us());
            clear();
        }
        {
            auto q = world->query<const Transform, const Picked>();
            float sum = 0;
            Timer t;
            q.each([&](Id, const Transform& tr, const Picked&) { sum += tr.x; });
            g_sink = sum;
            if (rec) st.add("mixed_table_and_sparse_query", t.us());
        }
        {
            auto q = world->query<const Picked>();
            uint32_t sum = 0;
            Timer t;
            q.each([&](Id, const Picked& p) { sum += p.by; });
            g_sink = float(sum);
            if (rec) st.add("sparse_only_query", t.us());
        }
        if (rec && cfg.n <= 12000) timeSnapshots(st);
    }
    // The snapshot's loop on plain arrays: one function, so the same machine code whatever store is around it.
    [[gnu::noinline]] static uint8_t* copyRows(uint8_t* to, const Id* ids, const Transform* tr, const Bounds* bd, const StrokeRef* sr, uint32_t rows) {
        for (uint32_t i = 0; i < rows; ++i, to += 52) {
            const uint32_t e = idx(ids[i]);
            std::memcpy(to, &e, 4);
            std::memcpy(to + 4, &tr[i], 24);
            std::memcpy(to + 28, &bd[i], 16);
            std::memcpy(to + 44, &sr[i], 8);
        }
        return to;
    }
    void timeSnapshots(Stats& st) {
        rowsOut.resize(size_t(cfg.n) * 56 + 4096);
        Timer t;
        uint8_t* to = rowsOut.data();
        for (uint32_t ti : tablesWith({cT, cB, cS})) {
            const dv::Table& tb = s->tables[ti];
            to = copyRows(to, tb.ids, col<Transform>(ti, cT), col<Bounds>(ti, cB), col<StrokeRef>(ti, cS), tb.rows);
        }
        st.add("snapshot_one_function", t.us());
        std::copy_n(s->tables[tTBS].ids, s->tables[tTBS].rows, idsCopy.begin());
        Timer t2;
        copyRows(rowsOut.data(), idsCopy.data(), col<Transform>(tTBS, cT), col<Bounds>(tTBS, cB), col<StrokeRef>(tTBS, cS), s->tables[tTBS].rows);
        st.add("snapshot_first_table_ids_elsewhere", t2.us());
        Timer t3;
        copyRows(rowsOut.data(), s->tables[tTBS].ids, col<Transform>(tTBS, cT), col<Bounds>(tTBS, cB), col<StrokeRef>(tTBS, cS), s->tables[tTBS].rows);
        st.add("snapshot_first_table", t3.us());
    }
    std::vector<uint8_t> rowsOut;
    std::vector<Id> idsCopy = std::vector<Id>(20000);
    void attachDetach(const uint32_t* ids, uint32_t k) {
        Highlight h{1, 1, 0, 1};
        for (uint32_t i = 0; i < k; ++i) s->add(id(ids[i]), cHL, &h);
        for (uint32_t i = 0; i < k; ++i) s->remove(id(ids[i]), cHL);
        dropLog();
    }
    void attachOne(uint32_t i) {
        Highlight h{1, 1, 0, 1};
        s->add(id(i), cHL, &h);
    }
    void detachOne(uint32_t i) {
        s->remove(id(i), cHL);
        dropLog();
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
    void reparent(const uint32_t* ids, const uint32_t* gs, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) s->set_parent(id(ids[i]), id(gs[i]));
        dropLog();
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
    void collectDelta(Bytes& out) {
        s->drain_changes([&](Id e, TypeId t, const void* v) {
            if (t == cT) out.putDelta(idx(e), *static_cast<const Transform*>(v));
        });
    }
    void snapshot(Bytes& out) {
        for (uint32_t ti : tablesWith({cT, cB, cS})) {
            const Transform* tr = col<Transform>(ti, cT);
            const Bounds* bd = col<Bounds>(ti, cB);
            const StrokeRef* sr = col<StrokeRef>(ti, cS);
            const dv::Table& tb = s->tables[ti];
            for (uint32_t i = 0; i < tb.rows; ++i) out.putSnap(idx(tb.ids[i]), tr[i], bd[i], sr[i]);
        }
    }
    void rtRegister() {
        dv::TypeDesc d;
        d.name = "RSpin";
        d.size = 8;
        d.align = 4;
        d.storage = Storage::Sparse;
        d.fields = {{"omega", 0, 4, 1, dv::Scalar::F32}, {"phase", 4, 4, 1, dv::Scalar::F32}};
        cRSpin = world->component(d);
    }
    void rtAttach(const uint32_t* ids, uint32_t k) {
        Spin sp{1, 0};
        for (uint32_t i = 0; i < k; ++i) s->add(id(ids[i]), cRSpin, &sp);
    }
    void rtIter() {
        dv::Pool& p = s->pools[s->meta[cRSpin].pool];
        for (uint32_t i = 0; i < p.count; ++i) spinStep(p.data + size_t(i) * p.elem);
    }
    void ctRegister() {}
    void ctAttach(const uint32_t* ids, uint32_t k) {
        Spin sp{1, 0};
        for (uint32_t i = 0; i < k; ++i) s->add(id(ids[i]), cSpin, &sp);
    }
    void ctIter() {
        dv::Pool& p = s->pools[s->meta[cSpin].pool];
        Spin* sp = reinterpret_cast<Spin*>(p.data);
        for (uint32_t i = 0; i < p.count; ++i) sp[i].phase += sp[i].omega * kDt;
    }
    void emitEvents(const uint32_t* targets, const float* imp, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) world->emit(id(targets[i]), BenchEvent{id(targets[i]), imp[i]});
        world->dispatch();
    }
    void passAllParallel(ThreadPool& pool, int threads) {
        std::vector<size_t> start;
        size_t total = 0;
        for (uint32_t ti : passTables) {
            start.push_back(total);
            total += s->tables[ti].rows;
        }
        pool.run(threads, [&](int i, int k) {
            auto [b, e] = splitRange(total, i, k);
            for (size_t j = 0; j < passTables.size(); ++j) {
                uint32_t ti = passTables[j];
                size_t s0 = start[j], s1 = s0 + s->tables[ti].rows;
                size_t lo = std::max(b, s0), hi = std::min(e, s1);
                if (lo >= hi) continue;
                const Transform* tr = col<Transform>(ti, cT);
                Bounds* bd = col<Bounds>(ti, cB);
                for (size_t r = lo - s0; r < hi - s0; ++r) updateBounds(tr[r], bd[r]);
            }
        });
    }

    void buildTree(const Tree& t) {
        cL = reg<LocalT>("LocalT", Storage::Table);
        cW = reg<WorldT>("WorldT", Storage::Table);
        uint32_t tab = table({cL, cW});
        reserve(tab, t.n);
        for (uint32_t i = 0; i < t.n; ++i) {
            Id e = s->create_in(tab);
            at<LocalT>(e, cL)->t = t.local[i];
        }
        for (uint32_t i = 0; i < t.n; ++i)
            if (t.parent[i] >= 0) s->set_parent(id(i), id(uint32_t(t.parent[i])));
        dropLog();
        s->drain_changes([](Id, TypeId, const void*) {});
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
    float worldX(uint32_t i) { return at<WorldT>(id(i), cW)->t.x; }
};

