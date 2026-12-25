// Where our store's time goes. Attach and detach, create and destroy, and new parents are rebuilt here from the store's
// own functions, one part more at a time; events go to handlers that do more each time; the full pass runs through each
// way of iterating.
// --variant query times the full pass alone. Prints "PART <what> <entities> <p50 in us> <step>"; the parts of a kind are cumulative.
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

// Query::run and its visit for two components, copied from world.hpp so that parts of it can be left out one at a time.
enum Without : unsigned { kNothing = 0, kIdAndSlot = 1, kPointerArrays = 2, kSparseBranches = 4, kColumnReads = 8, kSecondCall = 16 };
struct CopiedQuery {
    static constexpr size_t N = 2;
    dv::Store* store;
    std::array<TypeId, N> ids;
    std::array<bool, N> sparse;
    std::vector<TypeId> tableRequired, sparseRequired, sparseExcluded;
    std::vector<uint32_t> matched;

    template <unsigned Left, class F> __attribute__((noinline)) void run(F&& f) {
        dv::Store& s = *store;
        constexpr std::array<bool, N> writable{false, true};
        std::array<dv::Pool*, N> pools{};
        for (size_t k = 0; k < N; ++k)
            if (sparse[k]) pools[k] = &s.pools[size_t(s.meta[ids[k]].pool)];
        const bool checkSparse = !sparseRequired.empty() || !sparseExcluded.empty();
        std::byte* tag = s.tag_dummy;

        struct Read { std::byte* data; size_t elem; };
        auto visit = [&](dv::Table& tb, const std::array<dv::Column*, N>& cols, const std::array<Read, N>& read, uint32_t row) {
            Id e;
            uint32_t es = 0;
            if constexpr (!(Left & kIdAndSlot)) {
                e = tb.ids[row];
                es = tb.slots[row];
            }
            if constexpr (!(Left & kSparseBranches))
                if (checkSparse)
                    for (TypeId t : sparseExcluded)
                        if (s.pool_get_at(s.pools[size_t(s.meta[t].pool)], es)) return;
            auto place = [&](size_t k, std::byte*& ptr, int32_t& at) {
                if ((Left & kSparseBranches) || !sparse[k]) {
                    if constexpr (Left & kColumnReads) ptr = read[k].data + size_t(row) * read[k].elem;
                    else ptr = cols[k]->elem ? cols[k]->data + size_t(row) * cols[k]->elem : tag;
                    return true;
                }
                at = s.pool_index_at(*pools[k], es);
                if (at < 0) return false;
                ptr = pools[k]->elem ? pools[k]->data + size_t(at) * pools[k]->elem : tag;
                return true;
            };
            auto mark = [&](size_t k, int32_t at) {
                if ((Left & kSparseBranches) || !writable[k]) return;
                if (sparse[k] && pools[k]->elem) {
                    dv::mark_bit(pools[k]->dirty, pools[k]->summary, uint32_t(at));
                    pools[k]->dirty_flag = 1;
                    s.any_dirty = 1;
                } else if (!sparse[k] && checkSparse && cols[k]->elem) {
                    dv::mark_bit(cols[k]->dirty, cols[k]->summary, row);
                    cols[k]->dirty_flag = tb.dirty_flag = s.any_dirty = 1;
                }
            };
            if constexpr (Left & kPointerArrays) {
                std::byte *from = nullptr, *to = nullptr;
                int32_t fromAt = 0, toAt = 0;
                if (!place(0, from, fromAt) || !place(1, to, toAt)) return;
                f(Handle{e, es}, *reinterpret_cast<const Transform*>(from), *reinterpret_cast<Bounds*>(to));
                mark(0, fromAt);
                mark(1, toAt);
            } else {
                std::array<std::byte*, N> ptr{};
                std::array<int32_t, N> at{};
                for (size_t k = 0; k < N; ++k)
                    if (!place(k, ptr[k], at[k])) return;
                f(Handle{e, es}, *reinterpret_cast<const Transform*>(ptr[0]), *reinterpret_cast<Bounds*>(ptr[1]));
                for (size_t k = 0; k < N; ++k) mark(k, at[k]);
            }
        };
        auto columns = [&](uint32_t ti) {
            std::array<dv::Column*, N> cols{};
            dv::Table& tb = s.tables[ti];
            for (size_t k = 0; k < N; ++k)
                if (!sparse[k]) cols[k] = &tb.cols[s.col_index[size_t(ti) * s.stride + ids[k]]];
            return cols;
        };
        // The query's other way in, for sparse components alone: never taken here, but a second place that calls visit.
        if constexpr (!(Left & kSecondCall))
            if (tableRequired.empty() && !sparseRequired.empty()) {
                const dv::Pool& owners = s.pools[size_t(s.meta[sparseRequired[0]].pool)];
                for (uint32_t i = 0; i < owners.count; ++i) {
                    const dv::Loc& r = s.loc_at(owners.owner_slot[i]);
                    if (std::find(matched.begin(), matched.end(), r.table) != matched.end()) visit(s.tables[r.table], columns(r.table), {}, r.row);
                }
                return;
            }
        for (uint32_t ti : matched) {
            dv::Table& tb = s.tables[ti];
            const uint32_t rows = tb.rows;
            std::array<dv::Column*, N> cols = columns(ti);
            std::array<Read, N> read{};
            if constexpr (Left & kColumnReads)
                for (size_t k = 0; k < N; ++k) read[k] = {cols[k]->data, cols[k]->elem};
            for (uint32_t row = 0; row < rows; ++row) visit(tb, cols, read, row);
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

    enum Create { kId, kIdEntry, kSlots, kRow, kZeroed, kParent, kLogged, kFilled };
    // Store::create_in and Store::destroy for an element with a parent and no children, up to and including one part.
    template <Create Last> void createDestroyUpTo(uint32_t k, Rng& r) {
        dv::Table& tb = s->tables[tTBS];
        uint64_t seen = 0;
        for (uint32_t i = 0; i < k; ++i) {
            Id e = s->new_id();
            seen += s->slot_of(e);
            if constexpr (Last == kIdEntry) {
                s->index.insert(s->arena, e.v, i + 1);
                ids[i] = e;
            }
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
        if constexpr (Last == kIdEntry)
            for (uint32_t i = 0; i < k; ++i) s->index.erase(s->arena, ids[i].v);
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

    enum Reading { kValueOnly, kRowRead, kSlotChecked, kByHandle, kById };
    // Store::get of a Transform, from the value alone back to the lookup by id.
    template <Reading Last> void readAll(const std::vector<uint32_t>& picked, const std::vector<const Transform*>& values) {
        float sum = 0;
        for (size_t i = 0; i < picked.size(); ++i) {
            if constexpr (Last == kValueOnly) sum += values[i]->x;
            else if constexpr (Last == kById) sum += static_cast<const Transform*>(s->get(id(picked[i]), cT))->x;
            else if constexpr (Last == kByHandle) sum += static_cast<const Transform*>(s->get(handle(picked[i]), cT))->x;
            else {
                uint32_t slot = Last == kSlotChecked ? s->slot_of(handle(picked[i])) : picked[i] + 1;
                const dv::Loc& l = s->loc_at(slot);
                sum += reinterpret_cast<const Transform*>(s->col_base[size_t(l.table) * s->stride + cT])[l.row].x;
            }
        }
        g_sink = sum;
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
    std::vector<uint32_t> reads(100000);
    std::vector<const Transform*> values(reads.size());
    // Small boards give every element a velocity, so the plain table can be empty.
    auto fewerRows = [&](uint32_t a, uint32_t b) { return s.s->tables[a].rows < s.s->tables[b].rows; };
    const uint32_t fullest = *std::max_element(s.passTables.begin(), s.passTables.end(), fewerRows);
    struct Part { const char* what; const char* step; std::vector<double> us; };
    std::vector<Part> parts;
    auto forget = [&] { s.s->drain_changes([](Id, TypeId, const void*) {}); };

    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        size_t next = 0;
        // Each step starts as the workloads do: its batch picked afresh, and the caches full of other elements.
        auto time = [&](const char* what, const char* step, auto&& work) {
            const uint32_t* picked = sampler.take(k);
            for (uint32_t& g : groups) g = rng.below(cfg.groups);
            // Picked by row, so that neither the id table nor the records are warm.
            for (size_t i = 0; i < reads.size(); ++i) {
                uint32_t row = rng.below(s.s->tables[fullest].rows);
                reads[i] = Split::idx(s.s->tables[fullest].ids[row]);
                values[i] = s.col<Transform>(fullest, s.cT) + row;
            }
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
        if (cfg.variant != "query") {
            time("attach_detach", "slot checked against the handle, id read", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kSlot>(p, k); });
            time("attach_detach", "+ membership page and the pool's arrays", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kMembership>(p, k); });
            time("attach_detach", "+ value and change mark", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kValue>(p, k); });
            time("attach_detach", "+ count in the element's record", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kRecord>(p, k); });
            time("attach_detach", "+ log", [&](const uint32_t* p) { s.attachDetachUpTo<Split::kLog>(p, k); });
            time("attach_detach", "the store's add and remove, by handle", [&](const uint32_t* p) { s.attachDetachByHandle(p, k); });
            time("attach_detach", "the store's add and remove, by id", [&](const uint32_t* p) { s.attachDetach(p, k); });

            time("create_destroy", "new id, looked up in the id table", [&](const uint32_t*) { s.createDestroyUpTo<Split::kId>(k, rng); });
            time("create_destroy", "+ its id table entry, in and out again", [&](const uint32_t*) { s.createDestroyUpTo<Split::kIdEntry>(k, rng); });
            time("create_destroy", "+ slot and record", [&](const uint32_t*) { s.createDestroyUpTo<Split::kSlots>(k, rng); });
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

            time("reads", "100k values, their addresses known", [&](const uint32_t*) { s.readAll<Split::kValueOnly>(reads, values); });
            time("reads", "+ table and row from the element's record", [&](const uint32_t*) { s.readAll<Split::kRowRead>(reads, values); });
            time("reads", "+ slot checked against the handle", [&](const uint32_t*) { s.readAll<Split::kSlotChecked>(reads, values); });
            time("reads", "the store's get, by handle", [&](const uint32_t*) { s.readAll<Split::kByHandle>(reads, values); });
            time("reads", "the store's get, by id", [&](const uint32_t*) { s.readAll<Split::kById>(reads, values); });

            time("events", "10k emitted, nobody listening", [&](const uint32_t*) { s.emitAll<UnheardEvent>(targets.data(), k); });
            time("events", "+ handed to a handler that does nothing", [&](const uint32_t*) { s.emitAll<IgnoredEvent>(targets.data(), k); });
            time("events", "+ the velocity written, found by handle", [&](const uint32_t*) { s.emitAll<HandleEvent>(targets.data(), k); });
            time("events", "the same, found by id", [&](const uint32_t*) { s.emitEvents(targets.data(), impulses.data(), k); });

            time("events", "no events: the velocities written in one loop, by handle", [&](const uint32_t*) { s.addImpulses(targets.data(), k, true); });
            time("events", "no events: the velocities written in one loop, by id", [&](const uint32_t*) { s.addImpulses(targets.data(), k, false); });
        }

        auto query = s.world->query<const Transform, Bounds>();
        time("full_pass", "columns", [&](const uint32_t*) { s.fullPass<Split::kColumns>(); });
        time("full_pass", "columns, then marked changed", [&](const uint32_t*) { s.fullPass<Split::kColumnsMarked>(); });
        time("full_pass", "columns, marked, one row at a time", [&](const uint32_t*) { s.fullPass<Split::kOneAtATime>(); });
        time("full_pass", "columns, marked, sizes known only at run time", [&](const uint32_t*) { s.fullPass<Split::kRunTimeSizes>(); });
        time("full_pass", "the query's each_chunk", [&](const uint32_t*) {
            query.each_chunk([](size_t n, const Id*, const Transform* t, Bounds* b) { for (size_t i = 0; i < n; ++i) updateBounds(t[i], b[i]); });
        });
        auto sparse = [&](TypeId t) { return s.s->meta[t].pool >= 0; };
        CopiedQuery copied{s.s, {s.cT, s.cB}, {sparse(s.cT), sparse(s.cB)}, {s.cT, s.cB}, {}, {}, s.passTables};
        auto step = [](Id, const Transform& t, Bounds& b) { updateBounds(t, b); };
        time("full_pass", "each's loop copied", [&](const uint32_t*) { copied.run<kNothing>(step); });
        time("full_pass", "the copy without reading each row's id and slot", [&](const uint32_t*) { copied.run<kIdAndSlot>(step); });
        time("full_pass", "the copy without the two arrays per row", [&](const uint32_t*) { copied.run<kPointerArrays>(step); });
        time("full_pass", "the copy without the sparse branches", [&](const uint32_t*) { copied.run<kSparseBranches>(step); });
        time("full_pass", "the copy without reading column and size for every row", [&](const uint32_t*) { copied.run<kColumnReads>(step); });
        time("full_pass", "the copy without the second place that calls visit", [&](const uint32_t*) { copied.run<kSecondCall>(step); });
        time("full_pass", "the copy without the second place and the sparse branches", [&](const uint32_t*) { copied.run<kSecondCall | kSparseBranches>(step); });
        time("full_pass", "the copy without any of the five", [&](const uint32_t*) {
            copied.run<kIdAndSlot | kPointerArrays | kSparseBranches | kColumnReads | kSecondCall>(step);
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
