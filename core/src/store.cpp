#include "davinci/store.hpp"

#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <vector>

namespace dv {

namespace {

// Values are small and of few sizes, so most copies need no call.
DV_INLINE void copy_value(std::byte* to, const void* from, uint32_t n) {
    switch (n) {
    case 4: std::memcpy(to, from, 4); return;
    case 8: std::memcpy(to, from, 8); return;
    case 16: std::memcpy(to, from, 16); return;
    case 24: std::memcpy(to, from, 24); return;
    case 32: std::memcpy(to, from, 32); return;
    default: std::memcpy(to, from, n);
    }
}

template <class T> T* zeros(Arena* a, size_t n) {
    auto* p = static_cast<T*>(a->alloc(n * sizeof(T)));
    std::memset(static_cast<void*>(p), 0, n * sizeof(T));
    return p;
}

template <class T> void grow_zeroed(Arena* a, T*& p, size_t from, size_t to) {
    p = static_cast<T*>(a->realloc(p, to * sizeof(T)));
    std::memset(static_cast<void*>(p + from), 0, (to - from) * sizeof(T));
}

// Holds a copy of a value that points into the arena, which a reallocation during the write could move.
struct TempValue {
    alignas(16) std::byte small[256];
    std::vector<std::byte> big;
    const void* hold(const void* v, size_t n) {
        if (n <= sizeof(small)) {
            std::memcpy(small, v, n);
            return small;
        }
        big.assign(static_cast<const std::byte*>(v), static_cast<const std::byte*>(v) + n);
        return big.data();
    }
};

} // namespace

uint64_t layout_hash(const TypeDesc& d) {
    XXH3_state_t st;
    XXH3_64bits_reset(&st);
    uint32_t head[3] = {d.size, d.align, d.flags & kTypeTag};
    XXH3_64bits_update(&st, head, sizeof(head));
    for (const FieldDesc& f : d.fields) {
        XXH3_64bits_update(&st, f.name.data(), f.name.size());
        uint32_t v[4] = {f.offset, f.size, f.count, uint32_t(f.kind)};
        XXH3_64bits_update(&st, v, sizeof(v));
    }
    return XXH3_64bits_digest(&st);
}

namespace {
std::atomic<CompiledLayout> compiled_layouts_{nullptr};
} // namespace

void set_compiled_layouts(CompiledLayout find) { compiled_layouts_.store(find, std::memory_order_release); }

CompiledLayout compiled_layouts() { return compiled_layouts_.load(std::memory_order_acquire); }

namespace {

enum class NumKind : uint8_t { None, Float, Signed, Unsigned };

NumKind num_kind(Scalar k) {
    switch (k) {
    case Scalar::F32:
    case Scalar::F64: return NumKind::Float;
    case Scalar::I8:
    case Scalar::I16:
    case Scalar::I32:
    case Scalar::I64: return NumKind::Signed;
    case Scalar::U8:
    case Scalar::U16:
    case Scalar::U32:
    case Scalar::U64:
    case Scalar::Bool: return NumKind::Unsigned;
    default: return NumKind::None;
    }
}

// One field value, kept exact: integers never pass through double.
struct Number {
    NumKind kind = NumKind::None;
    double f = 0;
    int64_t i = 0;
    uint64_t u = 0;
};

template <class T> T load(const std::byte* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

Number read_num(Scalar k, const std::byte* p) {
    Number n;
    n.kind = num_kind(k);
    switch (k) {
    case Scalar::F32: n.f = load<float>(p); break;
    case Scalar::F64: n.f = load<double>(p); break;
    case Scalar::I8: n.i = load<int8_t>(p); break;
    case Scalar::I16: n.i = load<int16_t>(p); break;
    case Scalar::I32: n.i = load<int32_t>(p); break;
    case Scalar::I64: n.i = load<int64_t>(p); break;
    case Scalar::U8:
    case Scalar::Bool: n.u = load<uint8_t>(p); break;
    case Scalar::U16: n.u = load<uint16_t>(p); break;
    case Scalar::U32: n.u = load<uint32_t>(p); break;
    case Scalar::U64: n.u = load<uint64_t>(p); break;
    default: break;
    }
    return n;
}

// Out-of-range values saturate; NaN becomes zero.
template <class T> T to_int(const Number& n) {
    using L = std::numeric_limits<T>;
    switch (n.kind) {
    case NumKind::Float:
        if (std::isnan(n.f)) return 0;
        if (n.f <= double(L::min())) return L::min();
        if (n.f >= double(L::max())) return L::max();
        return T(n.f);
    case NumKind::Signed:
        if constexpr (L::is_signed) return T(std::clamp<int64_t>(n.i, int64_t(L::min()), int64_t(L::max())));
        else return n.i < 0 ? T(0) : T(std::min<uint64_t>(uint64_t(n.i), uint64_t(L::max())));
    case NumKind::Unsigned:
        if constexpr (L::is_signed) return T(std::min<uint64_t>(n.u, uint64_t(L::max())));
        else return T(std::min<uint64_t>(n.u, uint64_t(L::max())));
    default: return 0;
    }
}

template <class T> T to_float(const Number& n) {
    switch (n.kind) {
    case NumKind::Float: return T(n.f);
    case NumKind::Signed: return T(n.i);
    case NumKind::Unsigned: return T(n.u);
    default: return 0;
    }
}

void write_num(Scalar k, std::byte* p, const Number& n) {
    auto put = [&](auto x) { std::memcpy(p, &x, sizeof(x)); };
    switch (k) {
    case Scalar::F32: put(to_float<float>(n)); break;
    case Scalar::F64: put(to_float<double>(n)); break;
    case Scalar::I8: put(to_int<int8_t>(n)); break;
    case Scalar::I16: put(to_int<int16_t>(n)); break;
    case Scalar::I32: put(to_int<int32_t>(n)); break;
    case Scalar::I64: put(to_int<int64_t>(n)); break;
    case Scalar::U8: put(to_int<uint8_t>(n)); break;
    case Scalar::Bool: put(uint8_t(n.kind == NumKind::Float ? n.f != 0 : n.kind == NumKind::Signed ? n.i != 0 : n.u != 0)); break;
    case Scalar::U16: put(to_int<uint16_t>(n)); break;
    case Scalar::U32: put(to_int<uint32_t>(n)); break;
    case Scalar::U64: put(to_int<uint64_t>(n)); break;
    default: break;
    }
}

} // namespace

bool convert_by_name(const TypeInfo& from, const void* src, const TypeInfo& to, void* dst) {
    auto* in = static_cast<const std::byte*>(src);
    auto* out = static_cast<std::byte*>(dst);
    for (const FieldInfo& f : to.fields) {
        const FieldInfo* g = nullptr;
        for (const FieldInfo& c : from.fields)
            if (c.name.view() == f.name.view()) g = &c;
        if (!g) continue;
        uint32_t n = std::min(f.count, g->count);
        if (f.kind == g->kind && f.size == g->size) {
            std::memcpy(out + f.offset, in + g->offset, size_t(n) * f.size);
        } else if (num_kind(f.kind) != NumKind::None && num_kind(g->kind) != NumKind::None) {
            for (uint32_t k = 0; k < n; ++k) write_num(f.kind, out + f.offset + k * f.size, read_num(g->kind, in + g->offset + k * g->size));
        } else {
            return false;
        }
    }
    return true;
}

void IdSpans::insert(Arena* a, uint64_t key, IdSpan* span) {
    Tables t{a, *this};
    SteadyCore::insert(t, key, span);
}

void IdSpans::start(Arena* a) {
    cap = kMinCap;
    tab = Tables{a, *this}.make(cap);
}

IdSpan& IdSpans::search(uint64_t key) const {
    const Entry* e = entry(key);
    return e ? *e->span : *none;
}

void IdSpans::erase(Arena* a, uint64_t key) {
    Tables t{a, *this};
    SteadyCore::erase(t, key);
}

Released IdSpans::release_dropped(Arena* a, uint64_t now, uint64_t wait, size_t& budget) {
    for (size_t i = dropped.items.n; i-- > dropped.head && dropped.items.data[i].step == kUnstamped;) dropped.items.data[i].step = now;
    for (; !dropped.empty(); dropped.pop()) {
        Dropped& d = dropped.front();
        if (!d.t) continue;
        if (d.step + wait > now) return Released::Done;
        for (; d.done < d.bytes; d.done += Arena::kHuge) {
            if (budget < Arena::kHuge) return Released::Short;
            budget -= Arena::kHuge;
            a->discard(reinterpret_cast<std::byte*>(d.t) + d.done, std::min(Arena::kHuge, d.bytes - d.done));
        }
        if (a->in_ranges(d.t)) a->release_range(d.t, d.bytes, Arena::kPagesGone);
        else a->free(d.t);
    }
    return Released::Done;
}

Released IdSpans::settle(Arena* a, size_t& budget) {
    bool idle = changes == changes_seen;
    changes_seen = changes;
    if (!idle) return Released::Done;
    Tables t{a, *this};
    uint64_t buckets = budget / kMoveCharge, left = SteadyCore::settle(t, buckets);
    budget -= (buckets - left) * kMoveCharge;
    return resizing() ? Released::Short : Released::Done;
}

// A table still waiting to go back is reused first; otherwise tables of a huge page or more get a range, reused by size.
IdSpans::Entry* IdSpans::Tables::make(uint64_t n) {
    size_t bytes = n * sizeof(Entry);
    void* p = spans.take_dropped(n);
    if (!p && bytes >= Arena::kHuge) p = a->reserve_range(bytes);
    if (!p) p = a->alloc(bytes, 64);
    a->zero(p, bytes);
    return static_cast<Entry*>(p);
}

// Small tables go back to the heap at once; large ones wait their idle steps and go back within a step's budget.
void IdSpans::Tables::drop(Entry* t, uint64_t n) {
    if (!t) return;
    size_t bytes = n * sizeof(Entry);
    if (bytes < Arena::kHuge) a->free(t);
    else spans.dropped.push(a, Dropped{t, bytes, 0, kUnstamped});
}

// A dropped table of `n` buckets still waiting to go back is taken out of the wait, so a quick regrow reuses it.
IdSpans::Entry* IdSpans::take_dropped(uint64_t n) {
    for (size_t i = dropped.head; i < dropped.items.n; ++i)
        if (Dropped& d = dropped.items.data[i]; d.t && d.bytes == n * sizeof(Entry)) return std::exchange(d.t, nullptr);
    return nullptr;
}

Store* Store::create(Arena* a, uint16_t device) {
    Store* s = a->make<Store>();
    s->arena = a;
    s->device = device;
    s->ensure_stride(64);
    s->ensure_table_cap(16);
    s->tables.push(a, Table{});
    s->no_places = zeros<uint32_t>(a, kRunSlots);
    s->spans.none = zeros<IdSpan>(a, 1);
    std::fill_n(s->spans.none->places, IdSpan::kRuns, s->no_places);
    s->spans.start(a);
    s->grow_blocks();
    s->kid_lists.push(a, Vec<uint32_t>{});
    s->runs.push(a, Run{});
    s->blocks.push(a, RowBlock{0, 0, &s->no_link});
    uint32_t empty = s->table_for(nullptr, 0);
    DV_CHECK(empty == 1, "store: empty table must be table 1");
    return s;
}

// The same name with a layout already registered returns that type; a new layout becomes the next version.
void Store::set_delivery(TypeId t, std::string_view field, Delivery d) {
    if (t >= types.n) return;
    for (FieldInfo& f : types[t].fields)
        if (f.name.view() == field && f.kind == Scalar::Hash128 && f.delivery != d) {
            f.delivery = d;
            types[t].revision = ++registry_revision;
        }
}

void Store::adopt_deliveries(TypeId t, const TypeDesc& d) {
    if (t >= types.n) return;
    for (FieldInfo& f : types[t].fields)
        for (const FieldDesc& g : d.fields)
            if (g.name == f.name.view() && f.delivery != g.delivery) {
                f.delivery = g.delivery;
                types[t].revision = ++registry_revision;
            }
}

TypeId Store::register_type(const TypeDesc& desc) {
    uint64_t h = XXH3_64bits(desc.name.data(), desc.name.size());
    uint64_t lh = layout_hash(desc);
    if (const TypeId same = find_type(desc.name, lh); same != kNoType) return same;
    TypeDesc d = desc;
    auto latest = [&](uint32_t t) { return types[t].name.view() == d.name && types[t].next_version == kNoType && !(types[t].flags & kTypeDead); };
    uint32_t prev;
    bool has_prev = !(d.flags & kTypeDead) && type_by_name.find(h, latest, prev);
    if (has_prev && types[prev].version >= d.version) d.version = types[prev].version + 1;
    TypeId id = TypeId(types.n);
    TypeInfo ti;
    ti.name = Str::make(arena, d.name);
    if (!d.source.empty()) ti.source = Str::make(arena, d.source);
    ti.version = d.version;
    ti.size = d.size;
    ti.align = d.align;
    ti.flags = d.flags | (d.size == 0 ? uint32_t(kTypeTag) : 0u);
    ti.storage = d.storage;
    ti.layout_hash = lh;
    for (const FieldDesc& f : d.fields) ti.fields.push(arena, FieldInfo{Str::make(arena, f.name), f.offset, f.size, f.count, f.kind, f.delivery});
    if (d.defaults.size() == d.size)
        for (std::byte b : d.defaults) ti.defaults.push(arena, b);
    if (d.storage == Storage::Sparse) {
        Pool p;
        p.type = id;
        p.elem = d.size;
        ti.pool = int32_t(pools.n);
        pools.push(arena, p);
    }
    types.push(arena, ti);
    meta.push(arena, TypeMeta{d.size, ti.pool});
    by_type.push(arena, TypeBlocks{no_values, nullptr, nullptr, d.size});
    type_by_name.insert(arena, h, id);
    if (has_prev && types[prev].version < d.version) types[prev].next_version = id;
    ensure_stride(uint32_t(types.n));
    return id;
}

TypeId Store::find_type(std::string_view name) const {
    uint64_t h = XXH3_64bits(name.data(), name.size());
    uint32_t found;
    auto latest = [&](uint32_t t) { return types[t].name.view() == name && types[t].next_version == kNoType && !(types[t].flags & kTypeDead); };
    return type_by_name.find(h, latest, found) ? found : kNoType;
}

TypeId Store::find_type(std::string_view name, uint64_t layout) const {
    uint64_t h = XXH3_64bits(name.data(), name.size());
    uint32_t found;
    auto same = [&](uint32_t t) { return types[t].name.view() == name && types[t].layout_hash == layout; };
    return type_by_name.find(h, same, found) ? found : kNoType;
}

void Store::map_wire(TypeId local, TypeId wire) {
    if (local >= wire_of.n) wire_of.resize(arena, size_t(local) + 1, kNoType);
    if (wire >= local_of.n) local_of.resize(arena, size_t(wire) + 1, kNoType);
    wire_of[local] = wire;
    local_of[wire] = local;
}

void Store::ensure_stride(uint32_t ntypes) {
    if (ntypes <= stride) return;
    uint32_t ns = stride ? stride : 64;
    while (ns < ntypes) ns *= 2;
    size_t cells = size_t(table_cap) * ns;
    auto* ni = static_cast<int16_t*>(arena->alloc(cells * sizeof(int16_t) + 16));
    std::fill_n(ni, cells, int16_t(-1));
    for (uint32_t t = 0; t < table_cap && stride; ++t) std::copy_n(col_index + size_t(t) * stride, stride, ni + size_t(t) * ns);
    arena->free(col_index);
    col_index = ni;
    stride = ns;
}

void Store::ensure_table_cap(uint32_t n) {
    if (n <= table_cap) return;
    uint32_t nc = table_cap ? table_cap : 16;
    while (nc < n) nc *= 2;
    size_t cells = size_t(nc) * stride, old = size_t(table_cap) * stride;
    auto* ni = static_cast<int16_t*>(arena->alloc(cells * sizeof(int16_t) + 16));
    std::copy_n(col_index, old, ni);
    std::fill_n(ni + old, cells - old, int16_t(-1));
    arena->free(col_index);
    col_index = ni;
    table_cap = nc;
}

uint32_t Store::table_for(const TypeId* sorted, uint32_t n) {
    uint64_t h = XXH3_64bits(sorted, size_t(n) * sizeof(TypeId));
    uint32_t found;
    auto same = [&](uint32_t ti) {
        const Table& t = tables[ti];
        return t.ntypes == n && (n == 0 || std::memcmp(t.types, sorted, n * sizeof(TypeId)) == 0);
    };
    if (table_by_key.find(h, same, found)) return found;
    DV_CHECK(n < 32767, "store: too many components on one element");
    uint32_t idx = uint32_t(tables.n);
    ensure_table_cap(idx + 1);
    Table t;
    t.ntypes = n;
    t.key_hash = h;
    if (n) {
        t.types = static_cast<TypeId*>(arena->alloc(n * sizeof(TypeId)));
        std::memcpy(t.types, sorted, n * sizeof(TypeId));
        t.cols = static_cast<Column*>(arena->alloc(n * sizeof(Column)));
        for (uint32_t i = 0; i < n; ++i) {
            t.cols[i] = Column{};
            t.cols[i].elem = meta[sorted[i]].size;
            own_blocks(by_type[sorted[i]]);
        }
    }
    tables.push(arena, t);
    for (uint32_t i = 0; i < n; ++i) col_index[size_t(idx) * stride + sorted[i]] = int16_t(i);
    table_by_key.insert(arena, h, idx);
    return idx;
}

uint32_t Store::table_with(uint32_t from, TypeId add) {
    uint32_t to;
    if (tables[from].add_edges.find(add, [](uint32_t) { return true; }, to)) return to;
    const Table& f = tables[from];
    std::vector<TypeId> key(f.types, f.types + f.ntypes);
    key.insert(std::lower_bound(key.begin(), key.end(), add), add);
    to = table_for(key.data(), uint32_t(key.size()));
    tables[from].add_edges.insert(arena, add, to);
    tables[to].remove_edges.insert(arena, add, from);
    return to;
}

uint32_t Store::table_without(uint32_t from, TypeId rem) {
    uint32_t to;
    if (tables[from].remove_edges.find(rem, [](uint32_t) { return true; }, to)) return to;
    const Table& f = tables[from];
    std::vector<TypeId> key;
    key.reserve(f.ntypes);
    for (uint32_t i = 0; i < f.ntypes; ++i)
        if (f.types[i] != rem) key.push_back(f.types[i]);
    to = table_for(key.data(), uint32_t(key.size()));
    tables[from].remove_edges.insert(arena, rem, to);
    tables[to].add_edges.insert(arena, rem, from);
    return to;
}

// Room for twice the blocks in the arrays of every type.
void Store::grow_blocks() {
    uint32_t cap = std::max(64u, block_cap * 2);
    std::byte** nothing = zeros<std::byte*>(arena, cap);
    for (TypeBlocks& of : by_type) {
        if (of.values == no_values) {
            of.values = nothing;
            continue;
        }
        grow_zeroed(arena, of.values, block_cap, cap);
        grow_zeroed(arena, of.dirty, block_cap, cap);
        grow_zeroed(arena, of.changed, block_cap, cap);
    }
    arena->free(no_values);
    no_values = nothing;
    block_cap = cap;
}

// A type gets arrays of its own with the first table that has it.
void Store::own_blocks(TypeBlocks& of) {
    if (of.values != no_values) return;
    of.values = zeros<std::byte*>(arena, block_cap);
    of.dirty = zeros<uint64_t*>(arena, block_cap);
    of.changed = zeros<bool>(arena, block_cap);
}

// Where the links, values and marks of the table's k-th block of rows are.
void Store::set_block(const Table& t, uint32_t k) {
    uint32_t b = t.blocks[k];
    blocks[b].links = t.links + size_t(k) * kBlockRows;
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        const Column& c = t.cols[i];
        TypeBlocks& of = by_type[t.types[i]];
        of.values[b] = c.elem ? c.data + size_t(k) * kBlockRows * c.elem : tag_dummy;
        of.dirty[b] = c.dirty + size_t(k) * (kBlockRows / 64);
    }
}

void Store::add_block(uint32_t ti) {
    Table& t = tables[ti];
    uint32_t b = uint32_t(blocks.n), k = uint32_t(t.blocks.n);
    if (free_blocks.n) {
        b = free_blocks.back();
        free_blocks.pop();
    } else {
        DV_CHECK(b <= UINT32_MAX >> kBlockShift, "store: out of row blocks");
        if (b == block_cap) grow_blocks();
        blocks.push(arena, RowBlock{});
    }
    blocks[b] = {ti, k * kBlockRows, nullptr};
    t.blocks.push(arena, b);
    set_block(t, k);
}

// A heap block while small; past kHeapArray it moves once into a large range and from then on only commits pages.
void* Store::grow_array(void* p, uint64_t& reserved, size_t used, size_t need, size_t align) {
    if (reserved && need <= reserved) return p;
    if (!reserved && need <= kHeapArray) return arena->realloc(p, need, align);
    size_t want = std::max({need, arena->reserved() / 256, size_t(reserved) * 4});
    void* q = arena->reserve_range(want);
    if (!q) q = arena->reserve_range(want = need);
    bool range = q != nullptr;
    if (!range) {
        if (!reserved) return arena->realloc(p, need, align);
        q = arena->alloc(need, align);
    }
    if (used) std::memcpy(q, p, used);
    if (reserved) arena->release_range(p, reserved);
    else arena->free(p);
    reserved = range ? Arena::range_size(want) : 0;
    return q;
}

namespace {

// The arrays of a table or pool: base, bytes per entry, and the size of its range (0 in the heap).
template <class F> void each_array(Table& t, F&& f) {
    f(static_cast<void*>(t.ids), sizeof(Id), t.ids_reserved);
    f(static_cast<void*>(t.links), sizeof(Link), t.links_reserved);
    for (uint32_t i = 0; i < t.ntypes; ++i) f(static_cast<void*>(t.cols[i].data), size_t(t.cols[i].elem), t.cols[i].reserved);
}
template <class F> void each_array(Pool& p, F&& f) {
    f(static_cast<void*>(p.data), size_t(p.elem), p.data_reserved);
    f(static_cast<void*>(p.owner), sizeof(Id), p.owner_reserved);
}

// The whole huge pages of each array in a range from entry `from` to entry `to`.
template <class T, class F> void each_span(T& obj, uint32_t from, uint32_t to, F&& f) {
    each_array(obj, [&](void* base, size_t elem, uint64_t reserved) {
        if (!reserved || !elem) return;
        size_t a = align_up(size_t(from) * elem, Arena::kHuge), b = std::min<size_t>(align_up(size_t(to) * elem, Arena::kHuge), reserved);
        if (b > a) f(static_cast<std::byte*>(base) + a, b - a);
    });
}

// Regrowth counts given-back pages in again this fraction ahead of the writes, so it makes few calls.
constexpr uint32_t kCountInAhead = 8;

template <class T> bool any_range(T& obj) {
    bool any = false;
    each_array(obj, [&](void*, size_t, uint64_t reserved) { any |= reserved != 0; });
    return any;
}

// Pages above `ready` entries may have gone back, so they are counted in again before entries up to `n` are written.
template <class T> void count_in(Arena* a, T& obj, uint32_t n) {
    Tail& t = obj.tail;
    uint32_t to = uint32_t(std::min<uint64_t>(t.back_to, uint64_t(n) + n / kCountInAhead + 1));
    each_span(obj, t.ready, to, [&](std::byte* p, size_t bytes) { a->recommit(p, bytes); });
    t.ready = to < t.back_to ? to : UINT32_MAX;
    if (t.ready == UINT32_MAX) t.back_to = 0;
}

// The table or pool now holds `n` entries after adding one: the marks follow it.
template <class T> DV_INLINE void grew(Arena* a, T& obj, uint32_t n) {
    Tail& t = obj.tail;
    if (DV_LIKELY(n <= t.peak && n <= t.ready)) return;
    t.peak = std::max(t.peak, n);
    t.high = std::max(t.high, n);
    if (n > t.ready) count_in(a, obj, n);
}

// Gives back, top down a huge page at a time, the pages above the most entries held since the give-back was queued.
template <class T> Released release_above_peak(Arena* a, T& obj, size_t& budget) {
    Tail& t = obj.tail;
    t.ready = std::min(t.ready, t.peak);
    t.back_to = std::max(t.back_to, t.high);
    uint32_t k = 0;
    Released r = Released::Done;
    each_array(obj, [&](void* base, size_t elem, uint64_t reserved) {
        uint32_t i = k++;
        if (r == Released::Short || i < t.array) return;
        uint64_t lo = align_up(uint64_t(t.peak) * elem, Arena::kHuge);
        uint64_t hi = std::min<uint64_t>(i == t.array && t.cut ? t.cut : align_up(uint64_t(t.high) * elem, Arena::kHuge), reserved);
        for (; hi > lo; hi -= Arena::kHuge) {
            if (budget < Arena::kHuge) {
                t.array = i;
                t.cut = hi;
                r = Released::Short;
                return;
            }
            budget -= Arena::kHuge;
            a->decommit(static_cast<std::byte*>(base) + hi - Arena::kHuge, Arena::kHuge);
        }
    });
    if (r == Released::Short) return r;
    t.array = 0;
    t.cut = 0;
    t.high = t.peak;
    return r;
}

} // namespace

// Entries stay in step order, so one waiting for an earlier step is never held up behind later ones.
void Store::went_idle(Idle::Kind kind, uint32_t owner, uint32_t unit, uint64_t since) {
    idle.push_ordered(arena, Idle{kind, owner, unit, since}, [](const Idle& x, const Idle& y) { return x.step < y.step; });
}

// A group gets its own huge-page range, kept to small pages for sparse use; with no range left it comes from the heap.
std::byte* Store::new_group(bool huge_pages) {
    if (void* r = arena->reserve_range(Arena::kHuge)) {
        if (!huge_pages) arena->no_huge_pages(r, Arena::kHuge);
        arena->zero(r, Arena::kHuge);
        return static_cast<std::byte*>(r);
    }
    void* p = arena->alloc(Arena::kHuge, std::min(Arena::page_bytes(), Arena::kMaxAlign));
    std::memset(p, 0, Arena::kHuge);
    return static_cast<std::byte*>(p);
}

// A page's range is made on first use and its unit counted in again if it went back; the page enters the directory.
template <class SP> auto Store::page_in(SP& sp, uint32_t pg) {
    uint32_t g = pg / sp.kGroupPages, u = pg / sp.kUnitPages;
    if (pg >= sp.at.n) sp.at.resize(arena, size_t(pg) + 1, nullptr);
    if (g >= sp.bases.n) sp.bases.resize(arena, size_t(g) + 1, nullptr);
    if (u >= sp.units.n) sp.units.resize(arena, size_t(u) + 1, PageUnit{});
    if (!sp.bases[g]) sp.bases[g] = new_group(SP::kHugePages);
    PageUnit& unit = sp.units[u];
    if (unit.given_back) {
        arena->recommit(sp.address(u * sp.kUnitPages), sp.kUnitBytes);
        unit.given_back = 0;
    }
    using P = std::remove_pointer_t<decltype(sp.get(0))>;
    return sp.at[pg] = reinterpret_cast<P*>(sp.address(pg));
}

template <class SP> void Store::unuse(SP& sp, uint32_t pg, Idle::Kind kind, uint32_t owner) {
    PageUnit& unit = sp.units[pg / sp.kUnitPages];
    if (--unit.used) return;
    unit.empty_since = step;
    if (unit.queued) return;
    unit.queued = 1;
    went_idle(kind, owner, pg / sp.kUnitPages, step);
}

// A unit empty for kIdleSteps goes back and leaves the directory; one that emptied again since waits for its own time.
template <class SP> Released Store::release_unit(SP& sp, const Idle& e, size_t& budget) {
    PageUnit& unit = sp.units[e.unit];
    if (unit.used || unit.given_back) {
        unit.queued = 0;
        return Released::Done;
    }
    if (unit.empty_since + kIdleSteps > step) {
        went_idle(e.kind, e.owner, e.unit, unit.empty_since);
        return Released::Done;
    }
    if (budget < sp.kUnitBytes) return Released::Short;
    budget -= sp.kUnitBytes;
    uint32_t first = e.unit * sp.kUnitPages;
    arena->decommit(sp.address(first), sp.kUnitBytes);
    unit.given_back = 1;
    unit.queued = 0;
    for (uint32_t pg = first, end = std::min<uint32_t>(first + sp.kUnitPages, uint32_t(sp.at.n)); pg < end; ++pg) sp.at[pg] = nullptr;
    return Released::Done;
}

// A table or pool in ranges lost an entry: what it holds at the end of this step sets the peak a give-back keeps.
template <class T> void Store::shrank(T& obj, Idle::Kind kind, uint32_t owner, uint32_t live) {
    Tail& t = obj.tail;
    if (!t.ranged) return;
    if (t.queued && t.since != step) return;
    t.peak = live;
    if (t.queued) return;
    t.queued = 1;
    t.since = step;
    went_idle(kind, owner, 0, step);
}

// Once a tail's pages above its peak are back, any it held since above its live entries wait kIdleSteps more.
template <class T> Released Store::release_tail(T& obj, uint32_t live, const Idle& e, size_t& budget) {
    if (release_above_peak(arena, obj, budget) == Released::Short) return Released::Short;
    Tail& t = obj.tail;
    if (live < t.high) {
        t.peak = live;
        t.since = step;
        went_idle(e.kind, e.owner, 0, step);
    } else {
        t.queued = 0;
    }
    return Released::Done;
}

Released Store::release(const Idle& e, size_t& budget) {
    switch (e.kind) {
    case Idle::Records: return release_unit(pages, e, budget);
    case Idle::Members: return release_unit(pools[e.owner].member, e, budget);
    case Idle::TableTail: return release_tail(tables[e.owner], tables[e.owner].rows, e, budget);
    case Idle::PoolTail: return release_tail(pools[e.owner], pools[e.owner].count, e, budget);
    }
    return Released::Done;
}

void Store::give_back() {
    size_t budget = kGiveBackBytes;
    if (spans.release_dropped(arena, step, kIdleSteps, budget) == Released::Short) return;
    if (spans.settle(arena, budget) == Released::Short) return;
    for (size_t looked = 0; !idle.empty() && looked < kGiveBackLooks; ++looked) {
        Idle e = idle.front();
        if (e.step + kIdleSteps > step || release(e, budget) == Released::Short) return;
        idle.pop();
    }
}

void Store::table_reserve(uint32_t ti, uint32_t rows) {
    Table& t = tables[ti];
    if (rows <= t.cap) return;
    uint32_t nc = t.cap ? t.cap : 64;
    while (nc < rows) nc *= 2;
    t.ids = static_cast<Id*>(grow_array(t.ids, t.ids_reserved, size_t(t.rows) * sizeof(Id), size_t(nc) * sizeof(Id), 16));
    t.links = static_cast<Link*>(grow_array(t.links, t.links_reserved, size_t(t.rows) * sizeof(Link), size_t(nc) * sizeof(Link), 16));
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        Column& c = t.cols[i];
        if (c.elem) c.data = static_cast<std::byte*>(grow_array(c.data, c.reserved, size_t(t.rows) * c.elem, size_t(nc) * c.elem, 64));
        grow_zeroed(arena, c.dirty, t.cap / 64, nc / 64);
    }
    t.cap = nc;
    t.tail.ranged = any_range(t);
    for (uint32_t k = 0; k < t.blocks.n; ++k) set_block(t, k);
}

namespace {
// What a row's place says of where it is.
DV_INLINE uint32_t row_place(const Table& t, uint32_t row) { return t.blocks.data[row >> kRowBits] << kBlockShift | (row & kRowMask); }
} // namespace

// Marks above the last row are always clear, so a new row starts unmarked.
uint32_t Store::table_push(uint32_t ti, Id id) {
    Table& t = tables[ti];
    if (DV_UNLIKELY(t.rows == t.cap)) table_reserve(ti, t.rows + 1);
    uint32_t row = t.rows++;
    grew(arena, t, t.rows);
    if (DV_UNLIKELY(row >> kRowBits == t.blocks.n)) add_block(ti);
    t.ids[row] = id;
    return row;
}

void Store::table_remove_row(uint32_t ti, uint32_t row) {
    Table& t = tables[ti];
    uint32_t last = t.rows - 1, block = t.blocks[row >> kRowBits];
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        Column& c = t.cols[i];
        bool marked = get_bit(c.dirty, last);
        c.dirty[last >> 6] &= ~bit_of(last);
        if (row == last) continue;
        if (c.elem) copy_value(c.data + size_t(row) * c.elem, c.data + size_t(last) * c.elem, c.elem);
        if (marked) mark_in(by_type[t.types[i]], block, row & kRowMask).set();
        else c.dirty[row >> 6] &= ~bit_of(row);
    }
    if (row != last) {
        t.ids[row] = t.ids[last];
        t.links[row] = t.links[last];
        uint32_t& place = *seat_of(t.ids[row]).place;
        place = (place & kSparseMask) | row_place(t, row);
    }
    t.rows = last;
    // One empty block stays, so a row that comes and goes at a block's edge costs nothing.
    if (last + kBlockRows <= (t.blocks.n - 1) * kBlockRows) {
        uint32_t b = t.blocks.back();
        for (uint32_t i = 0; i < t.ntypes; ++i) by_type[t.types[i]].values[b] = nullptr;
        free_blocks.push(arena, b);
        t.blocks.pop();
    }
    shrank(t, Idle::TableTail, ti, last);
}

void Store::move_row(Id id, Seat seat, uint32_t to) {
    Loc l = loc_of(*seat.place);
    uint32_t from = l.table, srow = l.row;
    uint32_t drow = table_push(to, id);
    Table& src = tables[from];
    Table& dst = tables[to];
    dst.links[drow] = src.links[srow];
    for (uint32_t i = 0; i < dst.ntypes; ++i) {
        TypeId t = dst.types[i];
        int16_t si = col_index[size_t(from) * stride + t];
        if (si < 0) continue;
        Column& dc = dst.cols[i];
        Column& sc = src.cols[si];
        if (dc.elem) copy_value(dc.data + size_t(drow) * dc.elem, sc.data + size_t(srow) * sc.elem, dc.elem);
        if (get_bit(sc.dirty, srow)) mark_in(by_type[t], dst.blocks[drow >> kRowBits], drow & kRowMask).set();
    }
    table_remove_row(from, srow);
    *seat.place = (*seat.place & kSparseMask) | row_place(dst, drow);
}

// The lowest free run is reused first, so live elements pack low and the pages above them empty and go back.
void Store::start_run(IdSpan& span, Id id) {
    uint32_t r;
    if (uint64_t low = free_runs.lowest(); low != LowBits::kNone) {
        r = uint32_t(low);
        free_runs.erase(low);
    } else {
        DV_CHECK(runs.n <= UINT32_MAX >> kRunBits, "store: out of slots");
        r = uint32_t(runs.n);
        runs.push(arena, Run{});
    }
    uint32_t pg = r << kRunBits >> kPageBits;
    if (!pages.get(pg)) page_in(pages, pg);
    use(pages, pg);
    runs[r].first = id.v & ~kRunMask;
    span.places[IdSpan::run_in(id)] = &place_at(r << kRunBits);
    span.run[IdSpan::run_in(id)] = r;
    ++span.used;
}

Store::Seat Store::take_seat(Id id) {
    IdSpan* span = &spans.find(IdSpan::key(id));
    if (DV_UNLIKELY(span == spans.none)) {
        span = static_cast<IdSpan*>(arena->alloc(sizeof(IdSpan)));
        *span = *spans.none;
        spans.insert(arena, IdSpan::key(id), span);
    }
    uint32_t i = IdSpan::run_in(id), low = uint32_t(id.v & kRunMask);
    if (DV_UNLIKELY(!span->run[i])) start_run(*span, id);
    if (span->places[i][low]) return {};
    ++runs[span->run[i]].live;
    return {&span->places[i][low], span->run[i] << kRunBits | low};
}

// A run with nothing alive leaves its span, and a span with no runs goes.
void Store::free_seat(Id id) {
    IdSpan& span = spans.find(IdSpan::key(id));
    uint32_t i = IdSpan::run_in(id), r = span.run[i];
    span.places[i][id.v & kRunMask] = 0;
    ++links_version;
    if (--runs[r].live) return;
    runs[r].first = Run::kFree;
    free_runs.insert(arena, r);
    unuse(pages, r << kRunBits >> kPageBits, Idle::Records, 0);
    span.places[i] = no_places;
    span.run[i] = 0;
    if (--span.used) return;
    spans.erase(arena, IdSpan::key(id));
    arena->free(&span);
}

Id Store::new_id() {
    if (device >= next_counters.n) next_counters.resize(arena, size_t(device) + 1, 1);
    DV_CHECK(next_counters[device] <= Id::kCounterMask, "store: device %u ran out of ids", device);
    return Id(device, next_counters[device]++);
}

void Store::set_next_counter(uint16_t d, uint64_t next) {
    if (d >= next_counters.n) next_counters.resize(arena, size_t(d) + 1, 1);
    if (next > next_counters[d]) next_counters[d] = next;
}

Id Store::create(Id parent) {
    Id id = new_id();
    create_with_id(id, parent);
    return id;
}

bool Store::create_with_id(Id id, Id parent) { return create_in_with_id(id, 1, parent); }

Id Store::create_in(uint32_t table, Id parent) {
    Id id = new_id();
    create_in_with_id(id, table, parent);
    return id;
}

namespace {
// The first value of a component in a new row; zeros when none is given.
DV_INLINE void put_new(uint32_t place, const TypeBlocks& of, const void* value) {
    if (!of.size) return;
    uint32_t block = place >> kBlockShift, row = place & kRowMask;
    std::byte* at = of.values[block] + size_t(row) * of.size;
    if (value) copy_value(at, value, uint32_t(of.size));
    else std::memset(at, 0, of.size);
    Store::mark_in(of, block, row).set();
}
} // namespace

bool Store::create_in_with_id(Id id, uint32_t table, Id parent) {
    uint32_t place = create_row(id, table, parent);
    if (!place) return false;
    const Table& tb = tables[table];
    for (uint32_t i = 0; i < tb.ntypes; ++i) put_new(place, by_type[tb.types[i]], nullptr);
    return true;
}

bool Store::create_with(Id id, Id parent, std::span<const ComponentValue> values) {
    uint32_t table = table_of(values);
    const Table& tb = tables[table];
    // The columns may move as they get room, and with them a value that stands in one, so such values are copied first.
    if (DV_UNLIKELY(tb.rows == tb.cap)) {
        auto stands_here = [&](const ComponentValue& v) { return v.data && arena->owns(v.data) && v.type < meta.n; };
        if (std::any_of(values.begin(), values.end(), stands_here)) {
            std::vector<std::vector<std::byte>> held;
            std::vector<ComponentValue> copies(values.begin(), values.end());
            for (ComponentValue& v : copies) {
                if (!stands_here(v)) continue;
                auto* p = static_cast<const std::byte*>(v.data);
                v.data = held.emplace_back(p, p + meta[v.type].size).data();
            }
            return create_with(id, parent, copies);
        }
    }
    uint32_t place = create_row(id, table, parent);
    if (!place) return false;
    for (const ComponentValue& v : values) {
        if (DV_UNLIKELY(v.type >= by_type.n)) continue;
        if (const TypeBlocks& of = by_type.data[v.type]; DV_LIKELY(of.values[place >> kBlockShift] != nullptr)) put_new(place, of, v.data);
        else add(id, v.type, v.data);
    }
    return true;
}

uint32_t Store::table_of(std::span<const ComponentValue> values) {
    const int16_t* column = col_index + size_t(last_table) * stride;
    uint32_t n = 0;
    bool same = true;
    for (const ComponentValue& v : values) {
        if (v.type < stride && column[v.type] >= 0) ++n;
        else same &= v.type >= meta.n || meta[v.type].pool >= 0;
    }
    if (DV_LIKELY(same && tables[last_table].ntypes == n)) return last_table;
    std::vector<TypeId> types;
    for (const ComponentValue& v : values)
        if (v.type < meta.n && meta[v.type].pool < 0) types.push_back(v.type);
    std::sort(types.begin(), types.end());
    types.erase(std::unique(types.begin(), types.end()), types.end());
    return last_table = table_for(types.data(), uint32_t(types.size()));
}

uint32_t Store::create_row(Id id, uint32_t table, Id parent) {
    DV_CHECK(id.counter() != 0 && table > 0 && table < tables.n, "store: bad create");
    // A new element has no children, so no parent but itself can close a cycle.
    Seat above = seat_of(parent);
    bool has_parent = *above.place != 0;
    Seat seat = take_seat(id);
    if (!seat.slot) return 0;
    set_next_counter(id.device(), id.counter() + 1);
    uint32_t row = table_push(table, id);
    const Table& tb = tables[table];
    uint32_t place = *seat.place = row_place(tb, row);
    if (tb.ntypes) any_dirty = 1;
    tb.links[row] = Link{};
    if (has_parent) attach(seat.slot, tb.links[row], above.slot, link_of(*above.place));
    push_log(Op::Create, id, table, has_parent ? parent : Id{});
    return place;
}

void Store::destroy(Id id) {
    Seat seat = seat_of(id);
    uint32_t place = *seat.place;
    if (!place) return;
    Loc l = loc_of(place);
    Link& k = link_of(place);
    if (k.kids) {
        Vec<uint32_t>& v = kid_lists[k.kids];
        for (size_t i = 0; i < v.n; ++i) {
            Link& ck = link_at(v[i]);
            ck.parent = 0;
            ck.idx = 0;
            push_log(Op::Parent, id_at(v[i]));
            orphans.push(arena, Orphan{id_at(v[i]), id});
        }
        v.free(arena);
        free_kid_lists.push(arena, k.kids);
        k.kids = 0;
        ++links_version;
    }
    Id parent = k.parent ? id_at(k.parent) : Id{};
    if (k.parent) detach(k);
    if (place & kSparseMask)
        for (size_t i = 0; i < pools.n; ++i) {
            int32_t at = pool_index_at(pools[i], seat.slot);
            if (at < 0) continue;
            pool_remove(pools[i], seat.slot, uint32_t(at));
            push_log(Op::Remove, id, pools[i].type);
        }
    table_remove_row(l.table, l.row);
    push_log(Op::Destroy, id, l.table, parent);
    free_seat(id);
}

void* Store::add(Id id, TypeId t, const void* value) {
    Seat seat = seat_of(id);
    uint32_t place = *seat.place;
    DV_CHECK(place, "store: add to a dead element");
    DV_CHECK(t < meta.n, "store: unknown type %u", t);
    const TypeMeta m = meta[t];
    if (DV_UNLIKELY(value && m.size && arena->owns(value))) {
        TempValue tmp;
        return add(id, t, tmp.hold(value, m.size));
    }
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = place & kSparseMask ? pool_index_at(p, seat.slot) : -1;
        bool had = at >= 0;
        if (!had) {
            at = int32_t(p.count);
            pool_append(p, id, seat.slot);
            if ((place & kSparseMask) != kSparseMask) *seat.place += kOneSparse;
            push_log(Op::Add, id, t);
        }
        if (!p.elem) return tag_dummy;
        std::byte* d = p.data + size_t(at) * p.elem;
        if (value) copy_value(d, value, p.elem);
        else if (!had) std::memset(d, 0, p.elem);
        p.mark(uint32_t(at)).set();
        any_dirty = 1;
        return d;
    }
    const TypeBlocks& of = by_type[t];
    bool had = of.values[place >> kBlockShift] != nullptr;
    if (!had) {
        move_row(id, seat, table_with(blocks[place >> kBlockShift].table, t));
        place = *seat.place;
        push_log(Op::Add, id, t);
    }
    if (!of.size) return tag_dummy;
    uint32_t block = place >> kBlockShift, row = place & kRowMask;
    std::byte* d = of.values[block] + size_t(row) * of.size;
    if (value) copy_value(d, value, m.size);
    else if (!had) std::memset(d, 0, m.size);
    mark_in(of, block, row).set();
    any_dirty = 1;
    return d;
}

void* Store::get_sparse(Id id, TypeId t) const { return meta[t].pool < 0 ? nullptr : pool_get(pools[size_t(meta[t].pool)], id); }

void Store::remove(Id id, TypeId t) {
    if (t >= meta.n) return;
    Seat seat = seat_of(id);
    const TypeMeta m = meta[t];
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = pool_index_at(p, seat.slot);
        if (at < 0) return;
        pool_remove(p, seat.slot, uint32_t(at));
        if ((*seat.place & kSparseMask) != kSparseMask) *seat.place -= kOneSparse;
        push_log(Op::Remove, id, t);
        return;
    }
    uint32_t block = *seat.place >> kBlockShift;
    if (!by_type[t].values[block]) return;
    move_row(id, seat, table_without(blocks[block].table, t));
    push_log(Op::Remove, id, t);
}

void Store::mark(Id id, TypeId t) {
    if (t >= meta.n) return;
    const TypeMeta m = meta[t];
    if (!m.size) return;
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = pool_index(p, id);
        if (at < 0) return;
        p.mark(uint32_t(at)).set();
        any_dirty = 1;
        return;
    }
    uint32_t place = place_of(id), block = place >> kBlockShift;
    if (!by_type[t].values[block]) return;
    mark_in(by_type[t], block, place & kRowMask).set();
    any_dirty = 1;
}

// Index + 1 of the element's value in the pool, 0 when absent; a membership page is made on first use.
void Store::pool_set_index(Pool& p, uint32_t s, uint32_t i) {
    uint32_t pg = s >> kPageBits;
    MemberPage* m = p.member.get(pg);
    if (!m) {
        if (!i) return;
        m = page_in(p.member, pg);
    }
    uint32_t& at = m->at[s & (kPageSlots - 1)];
    if (!at && i) use(p.member, pg);
    else if (at && !i) unuse(p.member, pg, Idle::Members, uint32_t(meta[p.type].pool));
    at = i;
}

void Store::pool_append(Pool& p, Id id, uint32_t s) {
    if (p.count == p.cap) {
        uint32_t nc = p.cap ? p.cap * 2 : 64;
        if (p.elem) p.data = static_cast<std::byte*>(grow_array(p.data, p.data_reserved, size_t(p.count) * p.elem, size_t(nc) * p.elem, 64));
        p.owner = static_cast<Id*>(grow_array(p.owner, p.owner_reserved, size_t(p.count) * sizeof(Id), size_t(nc) * sizeof(Id), 16));
        grow_zeroed(arena, p.dirty, p.cap / 64, nc / 64);
        auto blocks_of = [](uint32_t cap) { return align_up((cap + kRowMask) >> kRowBits, 8); };
        grow_zeroed(arena, p.changed, blocks_of(p.cap), blocks_of(nc));
        p.cap = nc;
        p.tail.ranged = any_range(p);
    }
    uint32_t i = p.count++;
    grew(arena, p, p.count);
    p.owner[i] = id;
    pool_set_index(p, s, i + 1);
}

void Store::pool_remove(Pool& p, uint32_t s, uint32_t i) {
    uint32_t last = p.count - 1;
    if (i != last) {
        if (p.elem) copy_value(p.data + size_t(i) * p.elem, p.data + size_t(last) * p.elem, p.elem);
        p.owner[i] = p.owner[last];
        if (get_bit(p.dirty, last)) p.mark(i).set();
        else p.dirty[i >> 6] &= ~(uint64_t(1) << (i & 63));
        pool_set_index(p, seat_of(p.owner[i]).slot, i + 1);
    }
    p.dirty[last >> 6] &= ~(uint64_t(1) << (last & 63));
    p.count = last;
    pool_set_index(p, s, 0);
    shrank(p, Idle::PoolTail, uint32_t(meta[p.type].pool), last);
}

void Store::attach(uint32_t s, Link& link, uint32_t parent, Link& pk) {
    if (!pk.kids) {
        if (free_kid_lists.n) {
            pk.kids = free_kid_lists.back();
            free_kid_lists.pop();
        } else {
            pk.kids = uint32_t(kid_lists.n);
            kid_lists.push(arena, Vec<uint32_t>{});
        }
    }
    Vec<uint32_t>& v = kid_lists[pk.kids];
    link.parent = parent;
    link.idx = uint32_t(v.n);
    v.push(arena, s);
    ++links_version;
}

void Store::detach(Link& link) {
    Link& pk = link_at(link.parent);
    Vec<uint32_t>& v = kid_lists[pk.kids];
    uint32_t last = v[v.n - 1];
    v[link.idx] = last;
    link_at(last).idx = link.idx;
    v.pop();
    if (!v.n) {
        v.free(arena);
        free_kid_lists.push(arena, pk.kids);
        pk.kids = 0;
    }
    link.parent = 0;
    link.idx = 0;
    ++links_version;
}

bool Store::set_parent(Id id, Id parent) {
    Seat seat = seat_of(id);
    if (!*seat.place) return false;
    uint32_t s = seat.slot, ps = slot_of(parent);
    if (parent && (!ps || ps == s)) return false;
    Link& k = link_of(*seat.place);
    if (k.parent == ps) return true;
    // Only an element with children can become its own ancestor.
    if (ps && k.kids)
        for (uint32_t a = ps; a; a = link_at(a).parent)
            if (a == s) return false;
    if (k.parent) detach(k);
    if (ps) attach(s, k, ps, link_at(ps));
    push_log(Op::Parent, id, kNoType, parent);
    return true;
}

Id Store::copy(Id src, Id parent, Id root) {
    if (!alive(src) || (root && alive(root))) return Id{};
    std::vector<Id> order{src};
    for (size_t i = 0; i < order.size(); ++i)
        for (Id c : kids(order[i])) order.push_back(c);
    std::vector<Id> fresh;
    std::unordered_map<Id, Id, IdHash> map;
    fresh.reserve(order.size());
    for (Id s : order) {
        fresh.push_back(fresh.empty() && root ? root : new_id());
        map.emplace(s, fresh.back());
    }
    auto mapped = [&](Id v) -> Id {
        auto it = map.find(v);
        return it == map.end() ? v : it->second;
    };
    // Id fields to remap per type, with the offset of a sibling `board` field (references into another board stay).
    struct IdField {
        uint32_t offset;
        int64_t board;
    };
    std::unordered_map<TypeId, std::vector<IdField>> id_fields;
    auto fields_of = [&](TypeId t) -> const std::vector<IdField>& {
        auto [it, fresh_type] = id_fields.try_emplace(t);
        if (!fresh_type) return it->second;
        const TypeInfo& ti = types[t];
        for (const FieldInfo& f : ti.fields) {
            if (f.kind != Scalar::Id) continue;
            std::string_view name = f.name.view();
            int64_t board = -1;
            if (name.size() >= 2 && name.substr(name.size() - 2) == "id" && (name.size() == 2 || name[name.size() - 3] == '.')) {
                std::string want = std::string(name.substr(0, name.size() - 2)) + "board";
                for (const FieldInfo& g : ti.fields)
                    if (g.kind == Scalar::U64 && g.name.view() == want) board = g.offset;
            }
            for (uint32_t k = 0; k < f.count; ++k) it->second.push_back({f.offset + k * uint32_t(sizeof(Id)), board});
        }
        return it->second;
    };
    TempValue tmp;
    for (size_t i = 0; i < order.size(); ++i) {
        Id s = order[i], n = fresh[i];
        Id p = i == 0 ? parent : mapped(this->parent(s));
        create_with_id(n, p);
        uint32_t ss = slot_of(s);
        const Table& st = tables[loc(s)->table];
        std::vector<TypeId> comps(st.types, st.types + st.ntypes);
        if (place_at(ss) & kSparseMask)
            for (size_t pi = 0; pi < pools.n; ++pi)
                if (pool_get_at(pools[pi], ss)) comps.push_back(pools[pi].type);
        for (TypeId t : comps) {
            if (types[t].flags & kTypeNoCopy) continue;
            const void* v = get(s, t);
            if (meta[t].size) v = tmp.hold(v, meta[t].size);
            auto* d = static_cast<std::byte*>(add(n, t, v));
            if (!meta[t].size) continue;
            for (const IdField& f : fields_of(t)) {
                if (f.board >= 0) {
                    uint64_t board;
                    std::memcpy(&board, d + f.board, sizeof(board));
                    if (board) continue;
                }
                Id field;
                std::memcpy(&field, d + f.offset, sizeof(field));
                field = mapped(field);
                std::memcpy(d + f.offset, &field, sizeof(field));
            }
        }
    }
    return fresh[0];
}

void Store::push_log(Op op, Id id, TypeId t, Id other) { log.push(arena, StructOp{op, t, id, other}); }

} // namespace dv
