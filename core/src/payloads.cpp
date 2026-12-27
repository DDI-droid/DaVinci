#include "davinci/payloads.hpp"

#include <blake3.h>

#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

namespace dv {

// BLAKE3's first 128 bits.
Hash128 content_hash(const void* data, size_t n) {
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, data, n);
    uint8_t bytes[16];
    blake3_hasher_finalize(&hasher, bytes, sizeof(bytes));
    Hash128 out;
    std::memcpy(&out.lo, bytes, sizeof(out.lo));
    std::memcpy(&out.hi, bytes + sizeof(out.lo), sizeof(out.hi));
    if (!out) out.lo = 1;
    return out;
}

namespace {

// Memory from a board's arena, or from the heap when there is none.
void* take(Arena* arena, size_t n) {
    void* p = arena ? arena->alloc(n) : std::malloc(n);
    DV_CHECK(p, "payloads: no memory for %zu bytes", n);
    return p;
}

void give_back(Arena* arena, void* p) {
    if (arena) arena->free(p);
    else std::free(p);
}

} // namespace

const PayloadBytes* PayloadBytes::make(Arena* arena, const void* data, size_t n) {
    auto* b = new (take(arena, sizeof(PayloadBytes) + n)) PayloadBytes(arena, n);
    if (n) std::memcpy(static_cast<void*>(b + 1), data, n);
    return b;
}

void PayloadBytes::let_go(const PayloadBytes* b) {
    if (b->holders_.fetch_sub(1, std::memory_order_acq_rel) == 1) give_back(b->arena_, const_cast<PayloadBytes*>(b));
}

struct Payloads::Entry {
    // Null while the payload is named but not here.
    const PayloadBytes* bytes = nullptr;
    Hash128 previous;
    uint64_t touched = 0, born = 0;
    uint32_t refs = 0;
    bool pinned = false;
};

// Payloads by hash, with their bytes and buckets where the table itself stands.
struct Payloads::Table {
    using Bucket = SteadyEntry<std::pair<Hash128, Entry>, Hash128, SteadyFirst, Hash128Hash>;
    struct Buckets {
        Table& of;
        Bucket* make(uint64_t n) {
            void* p = take(of.arena, n * sizeof(Bucket));
            if (of.arena) of.arena->zero(p, n * sizeof(Bucket));
            else std::memset(p, 0, n * sizeof(Bucket));
            return static_cast<Bucket*>(p);
        }
        Bucket* reuse(uint64_t) { return nullptr; }
        void drop(Bucket* t, uint64_t n) { of.drop(t, n * sizeof(Bucket)); }
    };

    Arena* arena;
    SteadyCore<Bucket> core{};
    size_t bytes = 0;
    uint64_t arrivals = 0;
    // Large buckets the table grew out of go back a slice a step, so no step pays for all of them.
    void* dropped = nullptr;
    size_t dropped_bytes = 0;

    static Table* make(Arena* arena) { return new (take(arena, sizeof(Table))) Table{arena}; }
    static void end(Table* t) {
        t->core.each([](Bucket& b) {
            if (const PayloadBytes* bytes = b.item().second.bytes) PayloadBytes::let_go(bytes);
        });
        t->core.clear(Buckets{*t});
        give_back(t->arena, t);
    }
    Entry* find(Hash128 h) const {
        Bucket* b = core.entry(h);
        return b ? &b->item().second : nullptr;
    }
    Entry& at(Hash128 h) {
        if (Entry* e = find(h)) return *e;
        return core.insert(Buckets{*this}, h).item().second;
    }
    void erase(Hash128 h) { core.erase(Buckets{*this}, h); }
    void drop(void* t, size_t n) {
        if (!t) return;
        if (!arena || n < Arena::kHuge) return give_back(arena, t);
        arena->free(std::exchange(dropped, t));
        dropped_bytes = n;
    }
    void settle(uint64_t buckets) {
        core.settle(Buckets{*this}, buckets);
        if (!dropped) return;
        const size_t slice = std::min(Arena::kHuge, dropped_bytes);
        dropped_bytes -= slice;
        arena->discard(static_cast<std::byte*>(dropped) + dropped_bytes, slice);
        if (!dropped_bytes) arena->free(std::exchange(dropped, nullptr));
    }
};

Payloads::Table& Payloads::own_table() {
    if (!table_) table_ = Table::make(nullptr);
    return *table_;
}

Payloads::Table* Payloads::board_table() const { return agents_ ? static_cast<Table*>(agents_->store().arena->payloads) : nullptr; }

Payloads::Entry* Payloads::find(Hash128 h) const {
    for (const Table* t : {table_, board_table()})
        if (Entry* e = t ? t->find(h) : nullptr) return e;
    return nullptr;
}

size_t Payloads::count() const {
    const Table* b = board_table();
    return (table_ ? table_->core.live : 0) + (b ? b->core.live : 0);
}

size_t Payloads::bytes() const {
    const Table* b = board_table();
    return (table_ ? table_->bytes : 0) + (b ? b->bytes : 0);
}

uint64_t Payloads::arrivals() const {
    const Table* b = board_table();
    return (table_ ? table_->arrivals : 0) + (b ? b->arrivals : 0);
}

Hash128 Payloads::put(const void* data, size_t n, uint64_t step) {
    Hash128 h = content_hash(data, n);
    if (keep(h, data, n, step) && on_put) on_put(h, get(h)->data(), n);
    return h;
}

// Bytes agents' code puts that the board has already are only kept from being freed.
bool Payloads::keep(Hash128 h, const void* data, size_t n, uint64_t step) {
    const Table* b = board_table();
    if (Entry* e = b ? b->find(h) : nullptr; e && e->bytes) {
        e->touched = agents_->board_step();
        return false;
    }
    Table& t = own_table();
    Entry& e = t.at(h);
    bool fresh = !e.bytes;
    if (fresh) {
        e.bytes = PayloadBytes::make(t.arena, data, n);
        e.born = step;
        t.bytes += n;
        ++t.arrivals;
    }
    e.touched = step;
    if (!e.refs) unreferenced_.insert(h);
    return fresh;
}

const PayloadBytes* Payloads::get(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->bytes : nullptr;
}

std::shared_ptr<const PayloadBytes> Payloads::share(Hash128 h) const {
    const PayloadBytes* b = get(h);
    if (!b) return nullptr;
    b->holders_.fetch_add(1, std::memory_order_relaxed);
    return {b, &PayloadBytes::let_go};
}

bool Payloads::touch(Hash128 h, uint64_t step) {
    Entry* e = find(h);
    if (!e || !e->bytes) return false;
    e->touched = step;
    return true;
}

const PayloadBytes* Payloads::fetch(Hash128 h, uint64_t step) { return bring(backing, h, step); }

const PayloadBytes* Payloads::held(Hash128 h, uint64_t step) { return bring(local, h, step); }

// The one place where bytes come in from the disk or a peer, while the step waits.
const PayloadBytes* Payloads::bring(const Source& from, Hash128 h, uint64_t step) {
    if (const PayloadBytes* here = get(h)) return here;
    std::vector<std::byte> data;
    if (!from || !from(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    keep(h, data.data(), data.size(), step);
    return get(h);
}

const PayloadBytes* Payloads::newest_held(Hash128 h, uint64_t step, bool ask, Hash128& version) {
    constexpr int kVersions = 64;
    version = h;
    if (const auto* d = ask ? fetch(h, step) : held(h, step)) return d;
    for (int k = 0; k < kVersions && (version = previous(version)); ++k)
        if (const auto* d = held(version, step)) return d;
    version = {};
    return nullptr;
}

void Payloads::pin(Hash128 h, bool on) {
    if (Entry* e = find(h)) e->pinned = on;
}

uint32_t Payloads::refs(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->refs : 0;
}

uint64_t Payloads::born(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->born : 0;
}

Hash128 Payloads::previous(Hash128 h) const {
    const Entry* e = find(h);
    return e ? e->previous : Hash128{};
}

// References to a payload not held yet are counted too, so it is kept once it arrives.
void Payloads::ref(Hash128 h, int delta, uint64_t step) {
    if (!h) return;
    Entry& e = own_table().at(h);
    e.refs = uint32_t(int64_t(e.refs) + delta < 0 ? 0 : int64_t(e.refs) + delta);
    e.touched = step;
    if (e.refs) unreferenced_.erase(h);
    else unreferenced_.insert(h);
}

size_t Payloads::sweep(uint64_t step, uint64_t grace) {
    std::vector<Hash128> freed;
    // Leaves the set those referred to again, or freed.
    unreferenced_.erase_if([&](Hash128 h) {
        const Entry* e = table_->find(h);
        if (!e || e->refs) return true;
        if (e->pinned || step < e->touched + grace) return false;
        freed.push_back(h);
        return true;
    });
    for (Hash128 h : freed) {
        if (const PayloadBytes* bytes = table_->find(h)->bytes) {
            table_->bytes -= bytes->size();
            PayloadBytes::let_go(bytes);
        }
        table_->erase(h);
    }
    return freed.size();
}

// A board's go with its arena.
Payloads::~Payloads() {
    if (tracked_) tracked_->remove_system("dv.payloads");
    if (table_ && !table_->arena) Table::end(table_);
}

void Payloads::track(World& w) {
    if (w.deferred()) {
        agents_ = &w;
        return;
    }
    if (tracked_) tracked_->remove_system("dv.payloads");
    tracked_ = &w;
    Store& s = w.store();
    if (!table_) s.arena->payloads = table_ = Table::make(s.arena);
    held_.clear();
    table_->core.each([](Table::Bucket& b) { b.item().second.refs = 0; });
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r)
            for (uint32_t c = 0; c < s.tables[ti].ntypes; ++c) refresh(s, s.tables[ti].ids[r], s.tables[ti].types[c], w.step_number());
    for (size_t pi = 0; pi < s.pools.n; ++pi)
        for (uint32_t i = 0; i < s.pools[pi].count; ++i) refresh(s, s.pools[pi].owner[i], s.pools[pi].type, w.step_number());
    table_->core.each([&](const Table::Bucket& b) {
        if (!b.item().second.refs) unreferenced_.insert(b.item().first);
    });
    library_system(w, "dv.payloads", [this](World& wd) { observe(wd, wd.step_changes(), wd.step_ops()); });
}

// Allocates nothing when the element's references of type t did not change.
void Payloads::refresh(Store& s, Id id, TypeId t, uint64_t step) {
    if (has_hash_fields_.size() < s.type_count()) {
        size_t from = has_hash_fields_.size();
        has_hash_fields_.resize(s.type_count(), 0);
        for (size_t k = from; k < s.type_count(); ++k)
            for (const FieldInfo& f : s.type(TypeId(k)).fields) has_hash_fields_[k] |= f.kind == Scalar::Hash128;
    }
    if (t >= has_hash_fields_.size() || !has_hash_fields_[t]) return;
    constexpr size_t kInline = 16;
    Hash128 inline_now[kInline];
    std::vector<Hash128> many;
    size_t n = 0;
    for_each_hash(s, id, t, [&](Hash128 h) {
        if (n < kInline) inline_now[n] = h;
        else {
            if (many.empty()) many.assign(inline_now, inline_now + kInline);
            many.push_back(h);
        }
        ++n;
    });
    const Hash128* now = many.empty() ? inline_now : many.data();
    auto* found = held_.find(id.v);
    if (!found) {
        if (!n) return;
        found = held_.try_emplace(id.v).first;
    } else {
        size_t k = 0;
        bool same = true;
        for (const auto& [ht, h] : *found)
            if (ht == t) same = same && k < n && now[k++] == h;
        if (same && k == n) return;
    }
    // Only other tables change below, so this stays in place.
    auto& held = *found;
    size_t k = 0;
    for (const auto& [ht, h] : held)
        if (ht == t && k < n) {
            if (h != now[k]) table_->at(now[k]).previous = h;
            ++k;
        }
    for (auto e = held.begin(); e != held.end();) {
        if (e->first == t) {
            ref(e->second, -1, step);
            e = held.erase(e);
        } else {
            ++e;
        }
    }
    for (size_t k = 0; k < n; ++k) {
        ref(now[k], +1, step);
        held.emplace_back(t, now[k]);
    }
    if (held.empty()) held_.erase(id.v);
}

void Payloads::observe(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    Store& s = w.store();
    uint64_t step = w.step_number();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (op.op == Op::Destroy) {
            auto* held = held_.find(op.id.v);
            if (!held) continue;
            for (auto& [t, h] : *held) ref(h, -1, step);
            held_.erase(op.id.v);
        } else if (op.op == Op::Create && op.type < s.tables.n) {
            for (uint32_t i = 0; i < s.tables[op.type].ntypes; ++i) refresh(s, op.id, s.tables[op.type].types[i], step);
        } else if (op.op == Op::Add || op.op == Op::Remove) {
            refresh(s, op.id, op.type, step);
        }
    }
    for (const Change& c : changes) refresh(s, c.id, c.type, step);
    settle();
}

// Each table's resize moves on a little every step, so none waits for its next change to finish.
void Payloads::settle() {
    table_->settle(kSettleBuckets);
    held_.settle(kSettleBuckets);
    unreferenced_.settle(kSettleBuckets);
}

} // namespace dv
