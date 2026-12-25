// Where our store's time goes. Attach and detach, create and destroy, and new parents are rebuilt here from the store's
// own functions, one part more at a time; events go to handlers that do more each time; the full pass runs through each
// way of iterating.
// Prints "PART <what> <entities> <p50 in us> <step>"; the parts of a kind are cumulative.
#include "store_adapter.hpp"

using dv::Handle;
using dv::Op;

// The harness's event again, for handlers that do less with it.
struct UnheardEvent {
    Id target;
    float impulse;
};
struct IgnoredEvent {
    Id target;
    float impulse;
};
struct HandleEvent {
    Id target;
    float impulse;
    uint32_t slot;
};
DV_FIELDS(UnheardEvent, target, impulse)
DV_FIELDS(IgnoredEvent, target, impulse)
DV_FIELDS(HandleEvent, target, impulse, slot)

// Query::run's loop for two table components, copied from world.hpp without its sparse part, with the query's own fields.
struct CopiedQuery {
    static constexpr size_t N = 2;
    dv::Store* store;
    std::array<TypeId, N> ids;
    std::array<bool, N> sparse;
    std::vector<TypeId> sparseRequired, sparseExcluded;
    std::vector<uint32_t> matched;

    // OnceATable: a table's columns and sizes are read once, not again for every row.
    template <bool OnceATable, class F> __attribute__((noinline)) void run(F&& f) {
        dv::Store& s = *store;
        constexpr std::array<bool, N> writable{false, true};
        const bool checkSparse = !sparseRequired.empty() || !sparseExcluded.empty();
        std::byte* tag = s.tag_dummy;
        auto visit = [&](dv::Table& tb, const std::array<dv::Column*, N>& cols, uint32_t row) {
            Id e = tb.ids[row];
            uint32_t slot = tb.slots[row];
            std::array<std::byte*, N> at{};
            for (size_t k = 0; k < N; ++k) {
                if (sparse[k]) return;
                at[k] = cols[k]->elem ? cols[k]->data + size_t(row) * cols[k]->elem : tag;
            }
            f(Handle{e, slot}, *reinterpret_cast<const Transform*>(at[0]), *reinterpret_cast<Bounds*>(at[1]));
            for (size_t k = 0; k < N; ++k)
                if (writable[k] && checkSparse && cols[k]->elem) dv::mark_bit(cols[k]->dirty, cols[k]->summary, row);
        };
        for (uint32_t ti : matched) {
            dv::Table& tb = s.tables[ti];
            std::array<dv::Column*, N> cols{};
            for (size_t k = 0; k < N; ++k) cols[k] = &tb.cols[s.col_index[size_t(ti) * s.stride + ids[k]]];
            const uint32_t rows = tb.rows;
            if constexpr (OnceATable) {
                const std::byte* from = cols[0]->data;
                std::byte* to = cols[1]->data;
                const size_t fromSize = cols[0]->elem, toSize = cols[1]->elem;
                const Id* ids = tb.ids;
                const uint32_t* slots = tb.slots;
                for (uint32_t row = 0; row < rows; ++row)
                    f(Handle{ids[row], slots[row]}, *reinterpret_cast<const Transform*>(from + row * fromSize),
                      *reinterpret_cast<Bounds*>(to + row * toSize));
            } else {
                for (uint32_t row = 0; row < rows; ++row) visit(tb, cols, row);
            }
            dv::mark_all(cols[1]->dirty, cols[1]->summary, rows);
            cols[1]->dirty_flag = tb.dirty_flag = s.any_dirty = 1;
        }
    }
};

struct Split : V1Store {
    using V1Store::V1Store;
    std::vector<uint32_t> slots;
    std::vector<Id> ids;

    static Handle handle(uint32_t i) { return {id(i), i + 1}; }
    void start(const Board& b) {
        build(b);
        slots.resize(cfg.batch);
        ids.resize(cfg.batch);
        world->on<IgnoredEvent>([](dv::World&, Id, const IgnoredEvent&) {});
        world->on<HandleEvent>([this](dv::World&, Id, const HandleEvent& e) {
            if (auto* v = static_cast<Velocity*>(s->get(Handle{e.target, e.slot}, cV))) v->vx += e.impulse;
        });
        for (uint32_t i = 0; i < b.n; ++i) DV_CHECK(s->slot_of(id(i)) == i + 1, "element %u isn't in slot %u", i, i + 1);
    }

    enum Attach { kSlot, kMembership, kValue, kRecord, kLog };
    // Store::add and Store::remove for a sparse component the element hasn't got yet, up to and including one part.
    template <Attach Last> void attachDetachUpTo(const uint32_t* picked, uint32_t k) {
        dv::Pool& p = s->pools[size_t(s->meta[cHL].pool)];
        Highlight h{1, 1, 0, 1};
        uint64_t seen = 0;
        for (uint32_t i = 0; i < k; ++i) {
            uint32_t slot = s->slot_of(handle(picked[i]));
            Id e = s->id_at(slot);
            seen += e.v;
            if constexpr (Last >= kMembership) {
                seen += uint64_t(s->pool_index_at(p, slot));
                std::byte* d = s->pool_append(p, slot);
                if constexpr (Last >= kValue) {
                    std::memcpy(d, &h, sizeof h);
                    dv::mark_bit(p.dirty, p.summary, p.count - 1);
                    p.dirty_flag = 1;
                    s->any_dirty = 1;
                }
            }
            if constexpr (Last >= kRecord) ++s->link_at(slot).nsparse;
            if constexpr (Last >= kLog) s->push_log(Op::Add, e, cHL);
        }
        for (uint32_t i = 0; i < k; ++i) {
            uint32_t slot = s->slot_of(handle(picked[i]));
            Id e = s->id_at(slot);
            seen += e.v;
            if constexpr (Last >= kMembership) s->pool_remove(p, uint32_t(s->pool_index_at(p, slot)));
            if constexpr (Last >= kRecord) --s->link_at(slot).nsparse;
            if constexpr (Last >= kLog) s->push_log(Op::Remove, e, cHL);
        }
        dropLog();
        g_sink = float(seen);
    }
    void attachDetachByHandle(const uint32_t* picked, uint32_t k) {
        Highlight h{1, 1, 0, 1};
        for (uint32_t i = 0; i < k; ++i) s->add(handle(picked[i]), cHL, &h);
        for (uint32_t i = 0; i < k; ++i) s->remove(handle(picked[i]), cHL);
        dropLog();
    }

    enum Create { kId, kSlots, kRow, kZeroed, kParent, kLogged, kFilled };
    // Store::create_in and Store::destroy for an element with a parent and no children, up to and including one part.
    template <Create Last> void createDestroyUpTo(uint32_t k, Rng& r) {
        dv::Table& tb = s->tables[tTBS];
        uint64_t seen = 0;
        for (uint32_t i = 0; i < k; ++i) {
            Id e = s->new_id();
            seen += s->slot_of(e);
            if constexpr (Last >= kSlots) {
                uint32_t slot = s->take_slot(e);
                slots[i] = slot;
                ids[i] = e;
                if constexpr (Last >= kRow) {
                    dv::Loc& l = s->loc_at(slot);
                    l.table = tTBS;
                    l.row = s->table_push(tTBS, slot);
                    if constexpr (Last >= kZeroed) {
                        for (uint32_t c = 0; c < tb.ntypes; ++c) {
                            dv::Column& column = tb.cols[c];
                            std::memset(column.data + size_t(l.row) * column.elem, 0, column.elem);
                            dv::mark_bit(column.dirty, column.summary, l.row);
                            column.dirty_flag = 1;
                        }
                        tb.dirty_flag = 1;
                        s->any_dirty = 1;
                    }
                }
                Id parent = id(i % cfg.groups);
                if constexpr (Last >= kParent) s->attach(slot, s->slot_of(parent));
                if constexpr (Last >= kLogged) s->push_log(Op::Create, e, tTBS, parent);
                if constexpr (Last >= kFilled) fill(Handle{e, slot}, r);
            }
        }
        if constexpr (Last >= kSlots)
            for (uint32_t i = 0; i < k; ++i) {
                uint32_t slot = s->slot_of(Handle{ids[i], slots[i]});
                if constexpr (Last >= kParent) s->detach(slot);
                if constexpr (Last >= kRow) s->table_remove_row(tTBS, s->loc_at(slot).row);
                if constexpr (Last >= kLogged) s->push_log(Op::Destroy, ids[i], tTBS, id(i % cfg.groups));
                s->free_slot(slot);
            }
        dropLog();
        g_sink = float(seen);
    }
    void fill(Handle e, Rng& r) {
        Transform tr = makeTransform(r);
        *static_cast<Transform*>(s->get(e, cT)) = tr;
        updateBounds(tr, *static_cast<Bounds*>(s->get(e, cB)));
        *static_cast<StrokeRef*>(s->get(e, cS)) = {0, 0};
    }

    // Store::set_parent refuses an element's own descendant; the groups are elements too, so this happens here.
    bool allowed(uint32_t slot, uint32_t parent) const {
        const dv::Link& k = s->link_at(slot);
        if (parent == slot || k.parent == parent) return false;
        if (k.kids)
            for (uint32_t a = parent; a; a = s->link_at(a).parent)
                if (a == slot) return false;
        return true;
    }
    enum Reparent { kBoth, kMoved, kMovedLogged };
    template <Reparent Last> void reparentUpTo(const uint32_t* picked, const uint32_t* groups, uint32_t k) {
        uint64_t seen = 0;
        for (uint32_t i = 0; i < k; ++i) {
            uint32_t slot = s->slot_of(handle(picked[i])), parent = s->slot_of(handle(groups[i]));
            if (!allowed(slot, parent)) continue;
            ++seen;
            if constexpr (Last >= kMoved) {
                if (s->link_at(slot).parent) s->detach(slot);
                s->attach(slot, parent);
            }
            if constexpr (Last >= kMovedLogged) s->push_log(Op::Parent, id(picked[i]), dv::kNoType, id(groups[i]));
        }
        dropLog();
        g_sink = float(seen);
    }
    void reparentByHandle(const uint32_t* picked, const uint32_t* groups, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) s->set_parent(handle(picked[i]), handle(groups[i]));
        dropLog();
    }

    // What the handlers do, in one loop without events.
    void addImpulses(const uint32_t* targets, uint32_t k, bool byHandle) {
        for (uint32_t i = 0; i < k; ++i)
            if (auto* v = static_cast<Velocity*>(s->get(byHandle ? handle(targets[i]) : Handle{id(targets[i])}, cV))) v->vx += 0.5f;
    }
    template <class E> void emitAll(const uint32_t* targets, uint32_t k) {
        for (uint32_t i = 0; i < k; ++i) {
            E e{id(targets[i]), 0.5f};
            if constexpr (std::is_same_v<E, HandleEvent>) e.slot = targets[i] + 1;
            world->emit(e.target, e);
        }
        world->dispatch();
    }

    enum Pass { kColumns, kColumnsMarked, kOneAtATime, kRunTimeSizes };
    template <Pass How> void fullPass() {
        for (uint32_t ti : passTables) {
            dv::Table& tb = s->tables[ti];
            dv::Column &t = tb.cols[s->col_index[size_t(ti) * s->stride + cT]], &b = tb.cols[s->col_index[size_t(ti) * s->stride + cB]];
            const std::byte* from = t.data;
            std::byte* to = b.data;
            const size_t fromSize = How == kRunTimeSizes ? t.elem : sizeof(Transform), toSize = How == kRunTimeSizes ? b.elem : sizeof(Bounds);
            for (size_t row = 0, n = tb.rows; row < n; ++row) {
                Bounds& bounds = *reinterpret_cast<Bounds*>(to + row * toSize);
                updateBounds(*reinterpret_cast<const Transform*>(from + row * fromSize), bounds);
                // Keeps the compiler from joining rows into one vector.
                if constexpr (How == kOneAtATime) asm volatile("" : : "r"(&bounds));
            }
            if constexpr (How != kColumns) markAll(tb, b);
        }
    }
    void markAll(dv::Table& tb, dv::Column& c) {
        dv::mark_all(c.dirty, c.summary, tb.rows);
        c.dirty_flag = tb.dirty_flag = s->any_dirty = 1;
    }
};

int main(int argc, char** argv) {
    Config cfg = parseArgs(argc, argv);
    Board board = makeBoard(cfg.n, cfg.groups, false);
    Split s(cfg);
    s.start(board);
    const uint32_t k = cfg.batch;
    Sampler sampler(cfg.n, 7);
    Rng rng(99);
    std::vector<uint32_t> groups(k), targets(k);
    std::vector<float> impulses(k, 0.5f);
    struct Part { const char* what; const char* step; std::vector<double> us; };
    std::vector<Part> parts;
    auto forget = [&] { s.s->drain_changes([](Id, TypeId, const void*) {}); };

    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        size_t next = 0;
        // Each step starts as the workloads do: its batch picked afresh, and the caches full of other elements.
        auto time = [&](const char* what, const char* step, auto&& work) {
            const uint32_t* picked = sampler.take(k);
            for (uint32_t& g : groups) g = rng.below(cfg.groups);
            for (uint32_t& t : targets) t = board.dynamicIds[rng.below(uint32_t(board.dynamicIds.size()))];
            s.passAll();
            Timer t;
            work(picked);
            double us = t.us();
            forget();
            if (f == 0) parts.push_back({what, step, {}});
            if (f >= cfg.warmup) parts[next].us.push_back(us);
            ++next;
        };
        time("attach_detach", "slot checked against the handle, id read", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kSlot>(p, k); });
        time("attach_detach", "+ membership page and the pool's arrays", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kMembership>(p, k); });
        time("attach_detach", "+ value and change mark", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kValue>(p, k); });
        time("attach_detach", "+ count in the element's record", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kRecord>(p, k); });
        time("attach_detach", "+ log", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kLog>(p, k); });
        time("attach_detach", "the store's add and remove, by handle", [&](const uint32_t* p) { s.attachDetachByHandle(p, k); });
        time("attach_detach", "the store's add and remove, by id", [&](const uint32_t* p) { s.attachDetach(p, k); });

        time("create_destroy", "new id, looked up in the id table", [&](const uint32_t*) { s.createDestroyUpTo<Split::kId>(k, rng); });
        time("create_destroy", "+ slot, record and id table entry", [&](const uint32_t*) { s.createDestroyUpTo<Split::kSlots>(k, rng); });
        time("create_destroy", "+ table row", [&](const uint32_t*) { s.createDestroyUpTo<Split::kRow>(k, rng); });
        time("create_destroy", "+ zeroed columns and change marks", [&](const uint32_t*) { s.createDestroyUpTo<Split::kZeroed>(k, rng); });
        time("create_destroy", "+ parent looked up by id, child list", [&](const uint32_t*) { s.createDestroyUpTo<Split::kParent>(k, rng); });
        time("create_destroy", "+ log", [&](const uint32_t*) { s.createDestroyUpTo<Split::kLogged>(k, rng); });
        time("create_destroy", "+ the caller's values", [&](const uint32_t*) { s.createDestroyUpTo<Split::kFilled>(k, rng); });
        time("create_destroy", "the store's create and destroy, by id", [&](const uint32_t*) { s.createDestroy(k, rng); });

        time("new_parent", "both slots checked against the handles, and for a cycle", [&](const uint32_t* p) { s.reparentUpTo<Split::kBoth>(p, groups.data(), k); });
        time("new_parent", "+ out of one child list, into the other", [&](const uint32_t* p) { s.reparentUpTo<Split::kMoved>(p, groups.data(), k); });
        time("new_parent", "+ log", [&](const uint32_t* p) { s.reparentUpTo<Split::kMovedLogged>(p, groups.data(), k); });
        time("new_parent", "the store's set_parent, by handle", [&](const uint32_t* p) { s.reparentByHandle(p, groups.data(), k); });
        time("new_parent", "the store's set_parent, by id", [&](const uint32_t* p) { s.reparent(p, groups.data(), k); });

        time("events", "10k emitted, nobody listening", [&](const uint32_t*) { s.emitAll<UnheardEvent>(targets.data(), k); });
        time("events", "+ handed to a handler that does nothing", [&](const uint32_t*) { s.emitAll<IgnoredEvent>(targets.data(), k); });
        time("events", "+ the velocity written, found by handle", [&](const uint32_t*) { s.emitAll<HandleEvent>(targets.data(), k); });
        time("events", "the same, found by id", [&](const uint32_t*) { s.emitEvents(targets.data(), impulses.data(), k); });

        time("events", "no events: the velocities written in one loop, by handle", [&](const uint32_t*) { s.addImpulses(targets.data(), k, true); });
        time("events", "no events: the velocities written in one loop, by id", [&](const uint32_t*) { s.addImpulses(targets.data(), k, false); });

        auto query = s.world->query<const Transform, Bounds>();
        time("full_pass", "columns", [&](const uint32_t*) { s.fullPass<Split::kColumns>(); });
        time("full_pass", "columns, then marked changed", [&](const uint32_t*) { s.fullPass<Split::kColumnsMarked>(); });
        time("full_pass", "columns, marked, one row at a time", [&](const uint32_t*) { s.fullPass<Split::kOneAtATime>(); });
        time("full_pass", "columns, marked, sizes known only at run time", [&](const uint32_t*) { s.fullPass<Split::kRunTimeSizes>(); });
        time("full_pass", "the query's each_chunk", [&](const uint32_t*) {
            query.each_chunk([](size_t n, const Id*, const Transform* t, Bounds* b) { for (size_t i = 0; i < n; ++i) updateBounds(t[i], b[i]); });
        });
        auto sparse = [&](TypeId t) { return s.s->meta[t].pool >= 0; };
        CopiedQuery copied{s.s, {s.cT, s.cB}, {sparse(s.cT), sparse(s.cB)}, {}, {}, s.passTables};
        time("full_pass", "each's loop copied, columns and sizes read once a table", [&](const uint32_t*) {
            copied.run<true>([](Id, const Transform& t, Bounds& b) { updateBounds(t, b); });
        });
        time("full_pass", "each's loop copied, everything read again for every row", [&](const uint32_t*) {
            copied.run<false>([](Id, const Transform& t, Bounds& b) { updateBounds(t, b); });
        });
        time("full_pass", "the query's each", [&](const uint32_t*) { query.each([](Id, const Transform& t, Bounds& b) { updateBounds(t, b); }); });
        time("full_pass", "the query's each_tracked", [&](const uint32_t*) {
            query.each_tracked([](Id, const Transform& t, dv::Mut<Bounds> b) {
                Bounds next;
                updateBounds(t, next);
                *b = next;
            });
        });
    }
    for (Part& p : parts) {
        std::sort(p.us.begin(), p.us.end());
        std::printf("PART %s %u %.2f %s\n", p.what, cfg.n, p.us[p.us.size() / 2], p.step);
    }
}
