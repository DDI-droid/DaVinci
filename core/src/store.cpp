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

// A component's first value, zeros when none is given. Most are 8 to 32 bytes: two moves that may overlap, sooner done than a call of memcpy.
DV_INLINE void put(std::byte* to, const void* value, size_t size) {
    const auto* from = static_cast<const std::byte*>(value);
    if (!from) {
        std::memset(to, 0, size);
    } else if (size >= 16 && size <= 32) {
        std::memcpy(to, from, 16);
        if (size > 16) std::memcpy(to + size - 16, from + size - 16, 16);
    } else if (size >= 8 && size < 16) {
        std::memcpy(to, from, 8);
        std::memcpy(to + size - 8, from + size - 8, 8);
    } else {
        std::memcpy(to, from, size);
    }
}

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

void IdRuns::start(Arena* a, uint32_t* no_places) {
    none.places = no_places;
    cap = kMinCap;
    tab = Tables{a, *this}.make(cap);
}

const IdRuns::Entry& IdRuns::search(uint64_t key) const {
    const Entry* e = entry(key);
    return e ? *e : none;
}

const IdRuns::Entry& IdRuns::insert(Arena* a, uint64_t key, uint32_t* places, uint32_t run) {
    Tables t{a, *this};
    return SteadyCore::insert(t, key, places, run);
}

void IdRuns::erase(Arena* a, uint64_t key) {
    Tables t{a, *this};
    SteadyCore::erase(t, key);
}

Released IdRuns::release_dropped(Arena* a, uint64_t now, uint64_t wait, size_t& budget) {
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

Released IdRuns::settle(Arena* a, size_t& budget) {
    bool idle = changes == changes_seen;
    changes_seen = changes;
    if (!idle) return Released::Done;
    Tables t{a, *this};
    uint64_t buckets = budget / kMoveCharge, left = SteadyCore::settle(t, buckets);
    budget -= (buckets - left) * kMoveCharge;
    return resizing() ? Released::Short : Released::Done;
}

// A table still waiting to go back is reused first; otherwise tables of a huge page or more get a range, reused by size.
IdRuns::Entry* IdRuns::Tables::make(uint64_t n) {
    size_t bytes = n * sizeof(Entry);
    void* p = runs.take_dropped(n);
    if (!p && bytes >= Arena::kHuge) p = a->reserve_range(bytes);
    if (!p) p = a->alloc(bytes, 64);
    a->zero(p, bytes);
    return static_cast<Entry*>(p);
}

// Small tables go back to the heap at once; large ones wait their idle steps and go back within a step's budget.
void IdRuns::Tables::drop(Entry* t, uint64_t n) {
    if (!t) return;
    size_t bytes = n * sizeof(Entry);
    if (bytes < Arena::kHuge) a->free(t);
    else runs.dropped.push(a, Dropped{t, bytes, 0, kUnstamped});
}

// A dropped table of `n` buckets still waiting to go back is taken out of the wait, so a quick regrow reuses it.
IdRuns::Entry* IdRuns::take_dropped(uint64_t n) {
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
    s->kid_lists.push(a, Vec<uint32_t>{});
    s->runs.push(a, IdRun{});
    s->blocks.push(a, RowBlock{0, 0, &s->no_link});
    auto* no_places = static_cast<uint32_t*>(a->alloc(kRunSlots * sizeof(uint32_t)));
    std::fill_n(no_places, kRunSlots, 0u);
    s->id_table.start(a, no_places);
    uint32_t empty = s->table_for(nullptr, 0);
    DV_CHECK(empty == 1, "store: empty table must be table 1");
    s->lists.resize(a, 2, ComponentList{});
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

// The runs of bytes between the fields, before the first and after the last.
static std::vector<Gap> gaps_of(const TypeDesc& d) {
    std::vector<Gap> gaps;
    if (d.fields.empty()) return gaps;
    std::vector<std::pair<uint32_t, uint32_t>> used{{d.size, d.size}};
    for (const FieldDesc& f : d.fields) used.push_back({f.offset, f.offset + f.size * f.count});
    std::sort(used.begin(), used.end());
    uint32_t at = 0;
    for (const auto& [from, to] : used) {
        if (from > at) gaps.push_back({at, from - at});
        at = std::max(at, to);
    }
    return gaps;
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
    for (const Gap& g : gaps_of(d)) ti.gaps.push(arena, g);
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
    changed_types.push(arena, 0);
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
    for (size_t i = 0; i < cells; ++i) ni[i] = -1;
    for (uint32_t t = 0; t < table_cap && stride; ++t)
        for (uint32_t c = 0; c < stride; ++c) ni[size_t(t) * ns + c] = col_index[size_t(t) * stride + c];
    arena->free(col_index);
    col_index = ni;
    stride = ns;
}

void Store::ensure_table_cap(uint32_t n) {
    if (n <= table_cap) return;
    uint32_t nc = table_cap ? table_cap : 16;
    while (nc < n) nc *= 2;
    size_t cells = size_t(nc) * stride;
    auto* ni = static_cast<int16_t*>(arena->alloc(cells * sizeof(int16_t) + 16));
    size_t old = size_t(table_cap) * stride;
    for (size_t i = 0; i < cells; ++i) ni[i] = i < old ? col_index[i] : int16_t(-1);
    arena->free(col_index);
    col_index = ni;
    table_cap = nc;
}

void Store::ensure_block_cap(uint32_t n) {
    if (n <= block_cap) return;
    const uint32_t cap = std::bit_ceil(n);
    for (TypeMeta& m : meta)
        if (m.blocks) add_blocks(m, block_cap, cap);
    block_cap = cap;
}

void Store::add_blocks(TypeMeta& m, uint32_t from, uint32_t to) {
    m.blocks = static_cast<TypeBlock*>(arena->realloc(m.blocks, to * sizeof(TypeBlock)));
    std::fill(m.blocks + from, m.blocks + to, TypeBlock{});
    m.changed = static_cast<uint64_t*>(arena->realloc(m.changed, bit_words(to) * sizeof(uint64_t)));
    std::fill(m.changed + bit_words(from), m.changed + bit_words(to), 0);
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
        }
    }
    tables.push(arena, t);
    for (uint32_t i = 0; i < n; ++i) {
        col_index[size_t(idx) * stride + sorted[i]] = int16_t(i);
        if (TypeMeta& m = meta[sorted[i]]; !m.blocks) add_blocks(m, 0, block_cap);
    }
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

void Store::refresh_bases(uint32_t ti) {
    Table& t = tables[ti];
    for (uint32_t row = uint32_t(t.blocks.n) * kBlockRows; row < t.cap; row += kBlockRows) {
        DV_CHECK(blocks.n <= UINT32_MAX >> kBlockShift, "store: out of row blocks");
        t.blocks.push(arena, uint32_t(blocks.n));
        blocks.push(arena, RowBlock{ti, row, nullptr});
    }
    ensure_block_cap(uint32_t(blocks.n));
    for (uint32_t b : t.blocks) {
        const uint32_t row = blocks[b].row;
        blocks[b].links = t.links + row;
        for (uint32_t i = 0; i < t.ntypes; ++i) {
            const Column& c = t.cols[i];
            meta[t.types[i]].blocks[b] = {c.elem ? c.data + size_t(row) * c.elem : tag_dummy, c.dirty + row / 64};
        }
    }
}

namespace {

// Arrays that all start where a huge page does have the same row in the same few places of the L2 cache, so each starts some small pages in; one page apart, long loops got slower.
constexpr size_t kApart = 8192, kStarts = 64;
size_t start_in(const void* range, size_t size) { return uintptr_t(range) / size % kStarts * kApart; }
size_t start_of(const void* array) { return uintptr_t(array) % Arena::kHuge; }

} // namespace

// A heap block while small; past kHeapArray it moves once into a large range and from then on only commits pages.
void* Store::grow_array(void* p, uint64_t& reserved, size_t used, size_t need, size_t align) {
    if (reserved && need <= reserved) return p;
    if (!reserved && need <= kHeapArray) return arena->realloc(p, need, align);
    const size_t least = need + kStarts * kApart;
    size_t want = std::max({least, arena->reserved() / 256, size_t(reserved) * 4});
    void* range = arena->reserve_range(want);
    if (!range) range = arena->reserve_range(want = least);
    if (!range && !reserved) return arena->realloc(p, need, align);
    const size_t size = Arena::range_size(want), start = range ? start_in(range, size) : 0;
    void* q = range ? static_cast<std::byte*>(range) + start : arena->alloc(need, align);
    if (used) std::memcpy(q, p, used);
    if (reserved) arena->release_range(static_cast<std::byte*>(p) - start_of(p), reserved);
    else arena->free(p);
    reserved = range ? size - start : 0;
    return q;
}

namespace {

// The arrays of a table or pool: base, bytes per entry, and the room for it in its range (0 in the heap).
template <class F> void each_array(Table& t, F&& f) {
    f(static_cast<void*>(t.ids), sizeof(Id), t.ids_reserved);
    f(static_cast<void*>(t.links), sizeof(Link), t.links_reserved);
    for (uint32_t i = 0; i < t.ntypes; ++i) f(static_cast<void*>(t.cols[i].data), size_t(t.cols[i].elem), t.cols[i].reserved);
}
template <class F> void each_array(Pool& p, F&& f) {
    f(static_cast<void*>(p.data), size_t(p.elem), p.data_reserved);
    f(static_cast<void*>(p.owner), sizeof(Id), p.owner_reserved);
}

// How much of its range an array of n entries takes, in whole huge pages.
size_t taken(const void* base, uint64_t n, size_t elem) { return n ? align_up(start_of(base) + n * elem, Arena::kHuge) : 0; }

// The whole huge pages of each array in a range from entry `from` to entry `to`.
template <class T, class F> void each_span(T& obj, uint32_t from, uint32_t to, F&& f) {
    each_array(obj, [&](void* base, size_t elem, uint64_t reserved) {
        if (!reserved || !elem) return;
        size_t a = taken(base, from, elem), b = std::min<size_t>(taken(base, to, elem), start_of(base) + reserved);
        if (b > a) f(static_cast<std::byte*>(base) - start_of(base) + a, b - a);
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

// Asks for each huge page before entries up to `n` are the first written there, in every array that has outgrown its first 2 MB.
template <class T> void ask_huge(Arena* a, T& obj, uint32_t n) {
    const uint32_t from = std::exchange(obj.tail.asked, UINT32_MAX);
    each_array(obj, [&](void* base, size_t elem, uint64_t reserved) {
        if (!reserved || !elem || !a->asks_huge_pages()) return;
        const size_t start = start_of(base), first = align_up(start + Arena::kHuge, Arena::kHuge);
        const size_t lo = std::max(first, taken(base, from, elem)), hi = std::max(first, taken(base, n, elem));
        if (hi > lo) a->ask_huge_pages(static_cast<std::byte*>(base) - start + lo, hi - lo);
        obj.tail.asked = uint32_t(std::min<uint64_t>(obj.tail.asked, (hi - start) / elem));
    });
}

// The table or pool now holds `n` entries after adding one: the marks follow it.
template <class T> DV_INLINE void grew(Arena* a, T& obj, uint32_t n) {
    Tail& t = obj.tail;
    if (DV_LIKELY(n <= t.peak && n <= t.ready)) return;
    t.peak = std::max(t.peak, n);
    t.high = std::max(t.high, n);
    if (n > t.ready) count_in(a, obj, n);
    if (DV_UNLIKELY(n > t.asked)) ask_huge(a, obj, n);
}

// Gives back, top down a huge page at a time, the pages above the most entries held since the give-back was queued.
template <class T> Released release_above_peak(Arena* a, T& obj, size_t& budget) {
    Tail& t = obj.tail;
    t.ready = std::min(t.ready, t.peak);
    t.asked = std::min(t.asked, t.peak);
    t.back_to = std::max(t.back_to, t.high);
    uint32_t k = 0;
    Released r = Released::Done;
    each_array(obj, [&](void* base, size_t elem, uint64_t reserved) {
        uint32_t i = k++;
        if (r == Released::Short || i < t.array || !reserved) return;
        uint64_t lo = taken(base, t.peak, elem);
        uint64_t hi = std::min<uint64_t>(i == t.array && t.cut ? t.cut : taken(base, t.high, elem), start_of(base) + reserved);
        for (; hi > lo; hi -= Arena::kHuge) {
            if (budget < Arena::kHuge) {
                t.array = i;
                t.cut = hi;
                r = Released::Short;
                return;
            }
            budget -= Arena::kHuge;
            a->decommit(static_cast<std::byte*>(base) - start_of(base) + hi - Arena::kHuge, Arena::kHuge);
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
    PageUnit& unit = sp.units[u];
    const bool fresh = !sp.bases[g] || unit.given_back;
    if (!sp.bases[g]) sp.bases[g] = new_group(SP::kHugePages);
    if (unit.given_back) {
        arena->recommit(sp.address(u * sp.kUnitPages), sp.kUnitBytes);
        unit.given_back = 0;
    }
    // As with an array, the first 2 MB stay in small pages.
    if (SP::kHugePages && g && fresh) arena->ask_huge_pages(sp.bases[g], Arena::kHuge);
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
    case Idle::Places: return release_unit(pages, e, budget);
    case Idle::Members: return release_unit(pools[e.owner].member, e, budget);
    case Idle::TableTail: return release_tail(tables[e.owner], tables[e.owner].rows, e, budget);
    case Idle::PoolTail: return release_tail(pools[e.owner], pools[e.owner].count, e, budget);
    }
    return Released::Done;
}

void Store::give_back() {
    size_t budget = kGiveBackBytes;
    if (id_table.release_dropped(arena, step, kIdleSteps, budget) == Released::Short) return;
    if (id_table.settle(arena, budget) == Released::Short) return;
    for (size_t looked = 0; !idle.empty() && looked < kGiveBackLooks; ++looked) {
        Idle e = idle.front();
        if (e.step + kIdleSteps > step || release(e, budget) == Released::Short) return;
        idle.pop();
    }
}

void Store::table_reserve(Table& t, uint32_t rows) {
    if (rows <= t.cap) return;
    uint32_t nc = t.cap ? t.cap : 64;
    while (nc < rows) nc *= 2;
    t.ids = static_cast<Id*>(grow_array(t.ids, t.ids_reserved, size_t(t.rows) * sizeof(Id), size_t(nc) * sizeof(Id), 16));
    t.links = static_cast<Link*>(grow_array(t.links, t.links_reserved, size_t(t.rows) * sizeof(Link), size_t(nc) * sizeof(Link), 16));
    size_t ow = t.cap / 64, nw = nc / 64;
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        Column& c = t.cols[i];
        if (c.elem) c.data = static_cast<std::byte*>(grow_array(c.data, c.reserved, size_t(t.rows) * c.elem, size_t(nc) * c.elem, 64));
        c.dirty = static_cast<uint64_t*>(arena->realloc(c.dirty, nw * sizeof(uint64_t)));
        std::memset(c.dirty + ow, 0, (nw - ow) * sizeof(uint64_t));
    }
    t.cap = nc;
    t.tail.ranged = any_range(t);
    t.tail.asked = std::min(t.tail.asked, t.rows);
}

uint32_t Store::table_push(uint32_t ti, Id id, Link link) {
    Table& t = tables[ti];
    if (t.rows == t.cap) {
        table_reserve(t, t.rows + 1);
        refresh_bases(ti);
    }
    uint32_t row = t.rows++;
    grew(arena, t, t.rows);
    t.ids[row] = id;
    t.links[row] = link;
    return place_at_row(t, row);
}

void Store::table_remove_row(uint32_t ti, uint32_t row) {
    Table& t = tables[ti];
    uint32_t last = t.rows - 1;
    if (row != last) {
        const uint32_t to = place_at_row(t, row);
        for (uint32_t i = 0; i < t.ntypes; ++i) {
            const Column& c = t.cols[i];
            if (c.elem) std::memcpy(c.data + size_t(row) * c.elem, c.data + size_t(last) * c.elem, c.elem);
            if (get_bit(c.dirty, last)) {
                set_bit(c.dirty, row);
                mark_block(to >> kBlockShift, t.types[i]);
            } else {
                clear_bit(c.dirty, row);
            }
        }
        t.ids[row] = t.ids[last];
        t.links[row] = t.links[last];
        uint32_t& place = *seat_of(t.ids[row]).place;
        place = (place & kSparseMask) | to;
    }
    for (uint32_t i = 0; i < t.ntypes; ++i) clear_bit(t.cols[i].dirty, last);
    t.rows = last;
    shrank(t, Idle::TableTail, ti, last);
}

void Store::move_row(Id id, Seat seat, uint32_t to) {
    const auto [from, srow] = loc_of(*seat.place);
    const uint32_t place = table_push(to, id, link_of(*seat.place));
    Table& src = tables[from];
    Table& dst = tables[to];
    const uint32_t drow = dst.rows - 1;
    for (uint32_t i = 0; i < dst.ntypes; ++i) {
        TypeId t = dst.types[i];
        int16_t si = col_index[size_t(from) * stride + t];
        if (si < 0) continue;
        const Column& dc = dst.cols[i];
        const Column& sc = src.cols[si];
        if (dc.elem) std::memcpy(dc.data + size_t(drow) * dc.elem, sc.data + size_t(srow) * sc.elem, dc.elem);
        if (get_bit(sc.dirty, srow)) {
            set_bit(dc.dirty, drow);
            mark_block(place >> kBlockShift, t);
        }
    }
    table_remove_row(from, srow);
    *seat.place = (*seat.place & kSparseMask) | place;
}

// The lowest free run is used again first, so live entities pack low and the pages above them empty and go back.
const IdEntry& Store::start_run(Id id) {
    uint32_t r;
    if (uint64_t low = free_runs.lowest(); low != LowBits::kNone) {
        r = uint32_t(low);
        free_runs.erase(low);
    } else {
        DV_CHECK(runs.n <= UINT32_MAX >> kRunBits, "store: out of slots");
        r = uint32_t(runs.n);
        runs.push(arena, IdRun{});
    }
    const uint32_t s = r << kRunBits, pg = s >> kPageBits;
    if (!pages.get(pg)) page_in(pages, pg);
    use(pages, pg);
    runs[r].first = Id(id.v & ~uint64_t(kRunMask));
    return id_table.insert(arena, IdRuns::key(id), &place_at(s), r);
}

Store::Seat Store::take_seat(Id id) {
    const IdEntry& known = id_table.find(IdRuns::key(id));
    const IdEntry& e = known.run ? known : start_run(id);
    ++runs[e.run].live;
    return seat_in(e, id);
}

// A run whose last entity is gone leaves the id table.
void Store::free_seat(Id id, Seat seat) {
    const uint32_t r = seat.slot >> kRunBits;
    *seat.place = 0;
    ++links_version;
    if (--runs[r].live) return;
    id_table.erase(arena, IdRuns::key(id));
    free_runs.insert(arena, r);
    unuse(pages, seat.slot >> kPageBits, Idle::Places, 0);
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

Id Store::create(Id parent, std::span<const ComponentValue> values) {
    const Id id = new_id();
    place(id, parent, values);
    return id;
}

// What fills a board with entities: its few steps are compiled as one.
[[gnu::flatten]] Id Store::create(Id parent, uint32_t list, const ComponentValue* values) {
    const Id id = new_id();
    place(id, parent, list, values);
    return id;
}

bool Store::create_with_id(Id id, Id parent, std::span<const ComponentValue> values) {
    if (!claim(id)) return false;
    place(id, parent, values);
    return true;
}

Id Store::create_in(uint32_t table, Id parent) {
    DV_CHECK(table > 0 && table < tables.n, "store: bad create");
    Id id = new_id();
    place(id, table, parent);
    return id;
}

bool Store::create_in_with_id(Id id, uint32_t table, Id parent) {
    DV_CHECK(table > 0 && table < tables.n, "store: bad create");
    if (!claim(id)) return false;
    place(id, table, parent);
    return true;
}

bool Store::claim(Id id) {
    DV_CHECK(id.counter() != 0, "store: bad create");
    if (alive(id)) return false;
    set_next_counter(id.device(), id.counter() + 1);
    return true;
}

void Store::place(Id id, uint32_t table, Id parent) {
    const uint32_t at = *place_row(id, table, parent, Op::Create, table).place;
    const Table& tb = tables[table];
    const uint32_t row = tb.rows - 1;
    for (uint32_t i = 0; i < tb.ntypes; ++i) {
        const Column& c = tb.cols[i];
        if (!c.elem) continue;
        std::memset(c.data + size_t(row) * c.elem, 0, c.elem);
        set_bit(c.dirty, row);
        mark_block(at >> kBlockShift, tb.types[i]);
    }
}

uint32_t Store::find_list(std::span<const ComponentValue> values) {
    if (values.empty()) return 1;
    uint64_t key = 0;
    for (const ComponentValue& v : values) key = (std::rotl(key, 5) ^ v.type) * IdEntry::kGolden;
    uint32_t found;
    if (list_by_key.find(key, [&](uint32_t l) { return lists[l].of(values); }, found)) return last_list = found;
    for (auto v = values.begin(); v != values.end(); ++v) {
        const bool twice = std::any_of(values.begin(), v, [&](const ComponentValue& before) { return before.type == v->type; });
        if (twice || v->type >= meta.n || (types[v->type].flags & kTypeDead)) return 0;
    }
    ComponentList list;
    for (const ComponentValue& v : values) {
        list.types.push(arena, v.type);
        if (meta[v.type].pool < 0) list.table = table_with(list.table, v.type);
    }
    for (uint32_t i = 0; i < list.types.n; ++i) {
        const TypeId t = list.types[i];
        if (meta[t].pool >= 0) list.sparse.push(arena, i);
        else if (meta[t].size) list.cells.push(arena, {&tables[list.table].cols[col_index[size_t(list.table) * stride + t]], i, meta[t].size});
    }
    list_by_key.insert(arena, key, uint32_t(lists.n));
    lists.push(arena, list);
    return last_list = uint32_t(lists.n - 1);
}

void Store::forget_lists() {
    list_by_key.free(arena);
    last_list = 1;
}

void Store::place(Id id, Id parent, std::span<const ComponentValue> values) {
    if (const uint32_t list = list_of(values)) return place(id, parent, list, values.data());
    place(id, parent, 1, nullptr);
    for (const ComponentValue& v : values) add(id, v.type, v.value);
}

void Store::place(Id id, Id parent, uint32_t list, const ComponentValue* values) {
    ComponentList& made = lists[list];
    const Seat seat = place_row(id, made.table, parent, kMadeWith, list);
    adds_in_log += made.types.n;
    const uint32_t row = tables[made.table].rows - 1, block = *seat.place >> kBlockShift;
    for (const ComponentList::Cell& c : made.cells) {
        put(c.column->data + size_t(row) * c.size, values[c.value].value, c.size);
        set_bit(c.column->dirty, row);
    }
    if (made.marked_block != block || made.marked_for != drains) {
        for (const ComponentList::Cell& c : made.cells) mark_block(block, made.types[c.value]);
        made.marked_block = block;
        made.marked_for = drains;
    }
    for (uint32_t i : made.sparse) join(pools[size_t(meta[made.types[i]].pool)], id, seat, values[i].value);
}

Store::Seat Store::place_row(Id id, uint32_t table, Id parent, Op op, TypeId type) {
    const Seat seat = take_seat(id);
    *seat.place = table_push(table, id, Link{});
    // A new entity has no children, so no parent but itself can close a cycle.
    const Seat above = seat_of(parent);
    const bool under = *above.place && parent != id;
    if (under) attach(seat.slot, link_of(*seat.place), above.slot, link_of(*above.place));
    push_log(op, id, type, under ? parent : Id{});
    return seat;
}

void Store::destroy(Id id) {
    const Seat seat = seat_of(id);
    const uint32_t place = *seat.place;
    if (!place) return;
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
            note_last(pools[i].type, pool_at(pools[i], uint32_t(at)));
            pool_remove(pools[i], seat.slot, uint32_t(at));
            push_log(Op::Remove, id, pools[i].type);
        }
    const Loc l = loc_of(place);
    if (keeping_last)
        for (uint32_t i = 0; i < tables[l.table].ntypes; ++i) {
            const TypeId t = tables[l.table].types[i];
            note_last(t, placed(place, t, meta[t].size));
        }
    table_remove_row(l.table, l.row);
    push_log(Op::Destroy, id, l.table, parent);
    free_seat(id, seat);
}

void* Store::add(Id id, Seat seat, TypeId t, const void* value) {
    DV_CHECK(*seat.place, "store: add to a dead entity");
    DV_CHECK(t < meta.n, "store: unknown type %u", t);
    const TypeMeta& m = meta[t];
    TempValue tmp;
    if (value && m.size && arena->owns(value)) value = tmp.hold(value, m.size);
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        const int32_t at = pool_index_at(p, seat.slot);
        if (at < 0) {
            push_log(Op::Add, id, t);
            return join(p, id, seat, value);
        }
        if (!p.elem) return tag_dummy;
        std::byte* d = pool_at(p, uint32_t(at));
        if (value) std::memcpy(d, value, p.elem);
        mark_member(p, uint32_t(at));
        return d;
    }
    std::byte* d = placed(*seat.place, t, m.size);
    const bool had = d != nullptr;
    if (!had) {
        move_row(id, seat, table_with(loc_of(*seat.place).table, t));
        d = placed(*seat.place, t, m.size);
        push_log(Op::Add, id, t);
    }
    if (!m.size) return d;
    if (value) std::memcpy(d, value, m.size);
    else if (!had) std::memset(d, 0, m.size);
    mark_placed(*seat.place, t);
    return d;
}

std::byte* Store::join(Pool& p, Id id, Seat seat, const void* value) {
    std::byte* d = pool_append(p, id, seat.slot);
    if ((*seat.place & kSparseMask) != kSparseMask) *seat.place += kOneSparse;
    if (!p.elem) return tag_dummy;
    put(d, value, p.elem);
    mark_member(p, p.count - 1);
    return d;
}

void Store::remove(Id id, Seat seat, TypeId t) {
    if (!*seat.place || t >= meta.n) return;
    const TypeMeta& m = meta[t];
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = pool_index_at(p, seat.slot);
        if (at < 0) return;
        note_last(t, pool_at(p, uint32_t(at)));
        pool_remove(p, seat.slot, uint32_t(at));
        if ((*seat.place & kSparseMask) != kSparseMask) *seat.place -= kOneSparse;
        push_log(Op::Remove, id, t);
        return;
    }
    const uint32_t table = loc_of(*seat.place).table;
    if (!table_has(table, t)) return;
    note_last(t, placed(*seat.place, t, m.size));
    move_row(id, seat, table_without(table, t));
    push_log(Op::Remove, id, t);
}

void Store::mark(Id id, TypeId t) {
    const Seat seat = seat_of(id);
    if (!*seat.place || t >= meta.n) return;
    const TypeMeta& m = meta[t];
    if (!m.size) return;
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = pool_index_at(p, seat.slot);
        if (at >= 0) mark_member(p, uint32_t(at));
    } else if (placed(*seat.place, t, m.size)) {
        mark_placed(*seat.place, t);
    }
}

void Store::mark_rows(const Table& tb, TypeId t, uint32_t n) {
    each_block(tb, n, [&](uint32_t, uint32_t place, uint32_t rows) {
        const uint32_t block = place >> kBlockShift;
        uint64_t* dirty = meta[t].blocks[block].dirty;
        std::fill_n(dirty, rows / 64, ~uint64_t(0));
        if (rows % 64) dirty[rows / 64] |= (uint64_t(1) << rows % 64) - 1;
        mark_block(block, t);
    });
}

// Index + 1 of the entity's value in the pool, 0 when absent; a membership page is made on first use.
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

std::byte* Store::pool_append(Pool& p, Id id, uint32_t s) {
    if (p.count == p.cap) {
        uint32_t nc = p.cap ? p.cap * 2 : 64;
        if (p.elem) p.data = static_cast<std::byte*>(grow_array(p.data, p.data_reserved, size_t(p.count) * p.elem, size_t(nc) * p.elem, 64));
        p.owner = static_cast<Id*>(grow_array(p.owner, p.owner_reserved, size_t(p.count) * sizeof(Id), size_t(nc) * sizeof(Id), 16));
        p.dirty = static_cast<uint64_t*>(arena->realloc(p.dirty, size_t(nc / 64) * sizeof(uint64_t)));
        std::memset(p.dirty + p.cap / 64, 0, size_t(nc / 64 - p.cap / 64) * sizeof(uint64_t));
        uint64_t*& changed = meta[p.type].changed;
        const size_t was = bit_words(pool_blocks(p.cap)), now = bit_words(pool_blocks(nc));
        changed = static_cast<uint64_t*>(arena->realloc(changed, now * sizeof(uint64_t)));
        std::fill(changed + was, changed + now, 0);
        p.cap = nc;
        p.tail.ranged = any_range(p);
        p.tail.asked = std::min(p.tail.asked, p.count);
    }
    uint32_t i = p.count++;
    grew(arena, p, p.count);
    p.owner[i] = id;
    pool_set_index(p, s, i + 1);
    return p.elem ? p.data + size_t(i) * p.elem : nullptr;
}

void Store::pool_remove(Pool& p, uint32_t s, uint32_t i) {
    uint32_t last = p.count - 1;
    if (i != last) {
        if (p.elem) std::memcpy(p.data + size_t(i) * p.elem, p.data + size_t(last) * p.elem, p.elem);
        p.owner[i] = p.owner[last];
        if (get_bit(p.dirty, last)) mark_member(p, i);
        else clear_bit(p.dirty, i);
        pool_set_index(p, seat_of(p.owner[i]).slot, i + 1);
    }
    clear_bit(p.dirty, last);
    p.count = last;
    pool_set_index(p, s, 0);
    shrank(p, Idle::PoolTail, uint32_t(meta[p.type].pool), last);
}

void Store::attach(uint32_t s, Link& link, uint32_t parent, Link& parent_link) {
    if (!parent_link.kids) {
        if (free_kid_lists.n) {
            parent_link.kids = free_kid_lists.back();
            free_kid_lists.pop();
        } else {
            parent_link.kids = uint32_t(kid_lists.n);
            kid_lists.push(arena, Vec<uint32_t>{});
        }
    }
    Vec<uint32_t>& v = kid_lists[parent_link.kids];
    link.parent = parent;
    link.idx = uint32_t(v.n);
    v.push(arena, s);
    ++links_version;
}

void Store::detach(Link& link) {
    Link& parent_link = link_at(link.parent);
    Vec<uint32_t>& v = kid_lists[parent_link.kids];
    uint32_t last = v[v.n - 1];
    v[link.idx] = last;
    link_at(last).idx = link.idx;
    v.pop();
    if (!v.n) {
        v.free(arena);
        free_kid_lists.push(arena, parent_link.kids);
        parent_link.kids = 0;
    }
    link.parent = 0;
    link.idx = 0;
    ++links_version;
}

bool Store::set_parent(Id id, Id parent) {
    const Seat seat = seat_of(id);
    if (!*seat.place) return false;
    const Seat above = seat_of(parent);
    const uint32_t ps = *above.place ? above.slot : 0;
    if (parent && (!ps || ps == seat.slot)) return false;
    Link& k = link_of(*seat.place);
    if (k.parent == ps) return true;
    // Only an entity with children can become its own ancestor.
    if (ps && k.kids)
        for (uint32_t a = ps; a; a = link_at(a).parent)
            if (a == seat.slot) return false;
    if (k.parent) detach(k);
    if (ps) attach(seat.slot, k, ps, link_of(*above.place));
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
        const Table& st = tables[loc(s)->table];
        std::vector<TypeId> comps(st.types, st.types + st.ntypes);
        if (may_have_sparse(s))
            for (size_t pi = 0; pi < pools.n; ++pi)
                if (pool_get(pools[pi], s)) comps.push_back(pools[pi].type);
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

void Store::keep_last(TypeId t, bool on) {
    if (types[t].keeps_last == on) return;
    types[t].keeps_last = on;
    if (on) ++keeping_last;
    else --keeping_last;
}

void Store::note_last(TypeId t, const void* value) {
    if (!keeping_last || !types[t].keeps_last || !types[t].size) return;
    const size_t at = align_up(last_bytes.n, alignof(std::max_align_t)), size = types[t].size;
    last_bytes.reserve(arena, at + size);
    std::memcpy(last_bytes.data + at, value, size);
    last_bytes.n = at + size;
    last_values.push(arena, {log.n + adds_in_log, t, at});
}

} // namespace dv
