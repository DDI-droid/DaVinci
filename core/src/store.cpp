#include "davinci/store.hpp"

#include <xxhash.h>

#include <algorithm>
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

namespace {

uint64_t pow2_at_least(uint64_t n) {
    uint64_t c = IdSlots::kMinCap;
    while (c < n) c *= 2;
    return c;
}

void put(IdSlots::Entry* t, uint64_t cap, uint64_t key, uint32_t slot) {
    uint64_t m = cap - 1, i = mix_id(key) & m;
    while (t[i].key) i = (i + 1) & m;
    t[i] = {key, slot, 0};
}

// Backward-shift deletion keeps every probe chain unbroken without tombstones.
void remove_at(IdSlots::Entry* t, uint64_t cap, uint64_t i) {
    uint64_t m = cap - 1;
    for (uint64_t j = i;;) {
        j = (j + 1) & m;
        if (!t[j].key) break;
        uint64_t k = mix_id(t[j].key) & m;
        bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
        if (stays) continue;
        t[i] = t[j];
        i = j;
    }
    t[i] = {};
}

} // namespace

void IdSlots::insert(Arena* a, uint64_t key, uint32_t slot) {
    if (!old && (used + 1) * 2 > cap) resize(a, pow2_at_least(live * kSpread));
    put(tab, cap, key, slot);
    ++used;
    ++live;
    advance(a);
}

void IdSlots::erase(Arena* a, uint64_t key) {
    if (uint64_t i = locate(tab, cap, key); i < cap) {
        remove_at(tab, cap, i);
        --used;
    }
    if (uint64_t i = locate(old, old_cap, key); i < old_cap) old[i].slot = 0;
    --live;
    if (!old && cap > kMinCap && live * kShrinkBelow < cap) resize(a, std::max(pow2_at_least(live * kSpread), cap / kMaxShrink));
    advance(a);
}

void IdSlots::resize(Arena* a, uint64_t ncap) {
    old = cap ? tab : nullptr;
    old_cap = cap;
    moved = 0;
    if (next && next_cap == ncap) {
        tab = next;
    } else {
        a->free(next);
        tab = static_cast<Entry*>(a->alloc(ncap * sizeof(Entry), 64));
        a->zero(tab, ncap * sizeof(Entry));
    }
    next = nullptr;
    next_cap = touched = 0;
    cap = ncap;
    used = 0;
}

// Moves enough old buckets per change that the old table is empty before the new one is half full.
void IdSlots::advance(Arena* a) {
    if (!old) return prepare(a);
    for (uint64_t end = std::min(moved + std::max(kMove, old_cap * kSpread / cap), old_cap); moved < end; ++moved)
        if (old[moved].key && old[moved].slot) {
            put(tab, cap, old[moved].key, old[moved].slot);
            ++used;
        }
    if (moved < old_cap) return;
    a->free(old);
    old = nullptr;
    old_cap = 0;
}

// The next table is touched within the inserts left before the switch, so the switch never waits on the OS to
// fault in and zero a whole table.
void IdSlots::prepare(Arena* a) {
    if (!next) {
        if (!cap || used * kPrepareOf < cap * kPrepareFrom) return;
        next_cap = cap * 2;
        next = static_cast<Entry*>(a->alloc(next_cap * sizeof(Entry), 64));
        a->zero(next, next_cap * sizeof(Entry));
        touched = 0;
    }
    uint64_t bytes = next_cap * sizeof(Entry), changes_left = cap / 2 - cap * kPrepareFrom / kPrepareOf;
    for (uint64_t end = std::min(bytes, touched + bytes / changes_left); touched < end; touched += kTouchStep)
        reinterpret_cast<volatile char*>(next)[touched] = 0;
}

Store* Store::create(Arena* a, uint16_t device) {
    Store* s = a->make<Store>();
    s->arena = a;
    s->device = device;
    s->ensure_stride(64);
    s->ensure_table_cap(16);
    s->tables.push(a, Table{});
    s->kid_lists.push(a, Vec<uint32_t>{});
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
    uint32_t found;
    auto same_layout = [&](uint32_t t) { return types[t].name.view() == desc.name && types[t].layout_hash == lh; };
    if (type_by_name.find(h, same_layout, found)) return found;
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
    auto* nb = static_cast<std::byte**>(arena->alloc(cells * sizeof(std::byte*) + 16));
    auto* ni = static_cast<int16_t*>(arena->alloc(cells * sizeof(int16_t) + 16));
    for (size_t i = 0; i < cells; ++i) {
        nb[i] = nullptr;
        ni[i] = -1;
    }
    for (uint32_t t = 0; t < table_cap && stride; ++t)
        for (uint32_t c = 0; c < stride; ++c) {
            nb[size_t(t) * ns + c] = col_base[size_t(t) * stride + c];
            ni[size_t(t) * ns + c] = col_index[size_t(t) * stride + c];
        }
    arena->free(col_base);
    arena->free(col_index);
    col_base = nb;
    col_index = ni;
    stride = ns;
}

void Store::ensure_table_cap(uint32_t n) {
    if (n <= table_cap) return;
    uint32_t nc = table_cap ? table_cap : 16;
    while (nc < n) nc *= 2;
    size_t cells = size_t(nc) * stride;
    auto* nb = static_cast<std::byte**>(arena->alloc(cells * sizeof(std::byte*) + 16));
    auto* ni = static_cast<int16_t*>(arena->alloc(cells * sizeof(int16_t) + 16));
    size_t old = size_t(table_cap) * stride;
    for (size_t i = 0; i < cells; ++i) {
        nb[i] = i < old ? col_base[i] : nullptr;
        ni[i] = i < old ? col_index[i] : int16_t(-1);
    }
    arena->free(col_base);
    arena->free(col_index);
    col_base = nb;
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

void Store::refresh_bases(uint32_t ti) {
    Table& t = tables[ti];
    for (uint32_t i = 0; i < t.ntypes; ++i) col_base[size_t(ti) * stride + t.types[i]] = t.cols[i].elem ? t.cols[i].data : tag_dummy;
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

void Store::table_reserve(Table& t, uint32_t rows) {
    if (rows <= t.cap) return;
    uint32_t nc = t.cap ? t.cap : 64;
    while (nc < rows) nc *= 2;
    t.ids = static_cast<Id*>(grow_array(t.ids, t.ids_reserved, size_t(t.rows) * sizeof(Id), size_t(nc) * sizeof(Id), 16));
    t.slots = static_cast<uint32_t*>(grow_array(t.slots, t.slots_reserved, size_t(t.rows) * 4, size_t(nc) * 4, 16));
    size_t ow = t.cap / 64, nw = nc / 64, os = (ow + 63) / 64, ns = (nw + 63) / 64;
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        Column& c = t.cols[i];
        if (c.elem) c.data = static_cast<std::byte*>(grow_array(c.data, c.reserved, size_t(t.rows) * c.elem, size_t(nc) * c.elem, 64));
        c.dirty = static_cast<uint64_t*>(arena->realloc(c.dirty, nw * sizeof(uint64_t)));
        std::memset(c.dirty + ow, 0, (nw - ow) * sizeof(uint64_t));
        c.summary = static_cast<uint64_t*>(arena->realloc(c.summary, ns * sizeof(uint64_t)));
        std::memset(c.summary + os, 0, (ns - os) * sizeof(uint64_t));
    }
    t.cap = nc;
}

uint32_t Store::table_push(uint32_t ti, uint32_t s) {
    Table& t = tables[ti];
    if (t.rows == t.cap) {
        table_reserve(t, t.rows + 1);
        refresh_bases(ti);
    }
    uint32_t row = t.rows++;
    t.ids[row] = id_at(s);
    t.slots[row] = s;
    uint64_t clear = ~(uint64_t(1) << (row & 63));
    for (uint32_t i = 0; i < t.ntypes; ++i) t.cols[i].dirty[row >> 6] &= clear;
    return row;
}

void Store::table_remove_row(uint32_t ti, uint32_t row) {
    Table& t = tables[ti];
    uint32_t last = t.rows - 1;
    if (row != last) {
        for (uint32_t i = 0; i < t.ntypes; ++i) {
            Column& c = t.cols[i];
            if (c.elem) std::memcpy(c.data + size_t(row) * c.elem, c.data + size_t(last) * c.elem, c.elem);
            if (get_bit(c.dirty, last)) mark_bit(c.dirty, c.summary, row);
            else c.dirty[row >> 6] &= ~(uint64_t(1) << (row & 63));
        }
        t.ids[row] = t.ids[last];
        t.slots[row] = t.slots[last];
        loc_at(t.slots[row]).row = row;
    }
    uint64_t clear = ~(uint64_t(1) << (last & 63));
    for (uint32_t i = 0; i < t.ntypes; ++i) t.cols[i].dirty[last >> 6] &= clear;
    t.rows = last;
}

void Store::move_row(uint32_t s, uint32_t to) {
    Loc& l = loc_at(s);
    uint32_t from = l.table, srow = l.row;
    uint32_t drow = table_push(to, s);
    Table& src = tables[from];
    Table& dst = tables[to];
    for (uint32_t i = 0; i < dst.ntypes; ++i) {
        TypeId t = dst.types[i];
        int16_t si = col_index[size_t(from) * stride + t];
        if (si < 0) continue;
        Column& dc = dst.cols[i];
        Column& sc = src.cols[si];
        if (dc.elem) std::memcpy(dc.data + size_t(drow) * dc.elem, sc.data + size_t(srow) * sc.elem, dc.elem);
        if (get_bit(sc.dirty, srow)) {
            mark_bit(dc.dirty, dc.summary, drow);
            dc.dirty_flag = 1;
            dst.dirty_flag = 1;
        }
    }
    table_remove_row(from, srow);
    l.table = to;
    l.row = drow;
}

// Freed slots are reused first, most recent first, so the records in use stay compact and warm.
uint32_t Store::take_slot(Id id) {
    uint32_t s;
    if (free_slots.n) {
        s = free_slots.back();
        free_slots.pop();
    } else {
        DV_CHECK(next_slot < UINT32_MAX, "store: out of slots");
        s = next_slot++;
        if ((s >> kPageBits) >= pages.n) {
            auto* p = static_cast<RecPage*>(arena->alloc(sizeof(RecPage), 64));
            arena->zero(p, sizeof(RecPage));
            pages.push(arena, p);
        }
    }
    RecPage& p = page(s);
    uint32_t i = s & (kPageSlots - 1);
    p.id[i] = id;
    p.loc[i] = Loc{};
    p.link[i] = Link{};
    index.insert(arena, id.v, s);
    return s;
}

// A freed slot no longer holds its id, so a handle that still names it falls back to the id table.
void Store::free_slot(uint32_t s) {
    index.erase(arena, id_at(s).v);
    page(s).id[s & (kPageSlots - 1)] = Id{};
    free_slots.push(arena, s);
    ++links_version;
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

bool Store::create_in_with_id(Id id, uint32_t table, Id parent) {
    DV_CHECK(id.counter() != 0 && table > 0 && table < tables.n, "store: bad create");
    if (slot_of(id)) return false;
    set_next_counter(id.device(), id.counter() + 1);
    uint32_t s = take_slot(id);
    Loc& l = loc_at(s);
    l.table = table;
    l.row = table_push(table, s);
    Table& tb = tables[table];
    for (uint32_t i = 0; i < tb.ntypes; ++i) {
        Column& c = tb.cols[i];
        if (!c.elem) continue;
        std::memset(c.data + size_t(l.row) * c.elem, 0, c.elem);
        mark_bit(c.dirty, c.summary, l.row);
        c.dirty_flag = 1;
    }
    if (tb.ntypes) {
        tb.dirty_flag = 1;
        any_dirty = 1;
    }
    // A new element has no children, so no parent but itself can close a cycle.
    uint32_t ps = parent == id ? 0 : slot_of(parent);
    if (ps) attach(s, ps);
    push_log(Op::Create, id, table, ps ? parent : Id{});
    return true;
}

void Store::destroy(Handle h) {
    uint32_t s = slot_of(h);
    if (!s) return;
    Id id = id_at(s);
    Link& k = link_at(s);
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
    if (k.parent) detach(s);
    if (k.nsparse)
        for (size_t i = 0; i < pools.n; ++i) {
            int32_t at = pool_index_at(pools[i], s);
            if (at < 0) continue;
            pool_remove(pools[i], uint32_t(at));
            push_log(Op::Remove, id, pools[i].type);
        }
    Loc& l = loc_at(s);
    uint32_t table = l.table;
    table_remove_row(l.table, l.row);
    push_log(Op::Destroy, id, table, parent);
    free_slot(s);
}

void* Store::add(Handle h, TypeId t, const void* value) {
    uint32_t s = slot_of(h);
    DV_CHECK(s, "store: add to a dead element");
    Id id = id_at(s);
    DV_CHECK(t < meta.n, "store: unknown type %u", t);
    const TypeMeta m = meta[t];
    TempValue tmp;
    if (value && m.size && arena->owns(value)) value = tmp.hold(value, m.size);
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = pool_index_at(p, s);
        bool had = at >= 0;
        std::byte* d = had ? (p.elem ? p.data + size_t(at) * p.elem : nullptr) : pool_append(p, s);
        if (!had) {
            at = int32_t(p.count - 1);
            ++link_at(s).nsparse;
            push_log(Op::Add, id, t);
        }
        if (!p.elem) return tag_dummy;
        if (value) std::memcpy(d, value, p.elem);
        else if (!had) std::memset(d, 0, p.elem);
        mark_bit(p.dirty, p.summary, uint32_t(at));
        p.dirty_flag = 1;
        any_dirty = 1;
        return d;
    }
    Loc& l = loc_at(s);
    bool had = table_has(l.table, t);
    if (!had) move_row(s, table_with(l.table, t));
    Table& tb = tables[l.table];
    Column& c = tb.cols[col_index[size_t(l.table) * stride + t]];
    if (!had) push_log(Op::Add, id, t);
    if (!c.elem) return tag_dummy;
    std::byte* d = c.data + size_t(l.row) * c.elem;
    if (value) std::memcpy(d, value, c.elem);
    else if (!had) std::memset(d, 0, c.elem);
    mark_bit(c.dirty, c.summary, l.row);
    c.dirty_flag = 1;
    tb.dirty_flag = 1;
    any_dirty = 1;
    return d;
}

void Store::remove(Handle h, TypeId t) {
    uint32_t s = slot_of(h);
    if (!s || t >= meta.n) return;
    Id id = id_at(s);
    const TypeMeta m = meta[t];
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = pool_index_at(p, s);
        if (at < 0) return;
        pool_remove(p, uint32_t(at));
        --link_at(s).nsparse;
        push_log(Op::Remove, id, t);
        return;
    }
    Loc& l = loc_at(s);
    if (!table_has(l.table, t)) return;
    move_row(s, table_without(l.table, t));
    push_log(Op::Remove, id, t);
}

void Store::mark(Handle h, TypeId t) {
    uint32_t s = slot_of(h);
    if (!s || t >= meta.n) return;
    const TypeMeta m = meta[t];
    if (!m.size) return;
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t at = pool_index_at(p, s);
        if (at < 0) return;
        mark_bit(p.dirty, p.summary, uint32_t(at));
        p.dirty_flag = 1;
        any_dirty = 1;
        return;
    }
    const Loc& l = loc_at(s);
    int16_t ci = col_index[size_t(l.table) * stride + t];
    if (ci < 0) return;
    Table& tb = tables[l.table];
    mark_bit(tb.cols[ci].dirty, tb.cols[ci].summary, l.row);
    tb.cols[ci].dirty_flag = 1;
    tb.dirty_flag = 1;
    any_dirty = 1;
}

// Index + 1 of the element's value in the pool, 0 when absent; a membership page is made on first use.
void Store::pool_set_index(Pool& p, uint32_t s, uint32_t i) {
    uint32_t pg = s >> kPageBits;
    if (pg >= p.member.n) p.member.resize(arena, size_t(pg) + 1, nullptr);
    if (!p.member[pg]) {
        if (!i) return;
        p.member[pg] = static_cast<uint32_t*>(arena->alloc(kPageSlots * sizeof(uint32_t)));
        std::memset(p.member[pg], 0, kPageSlots * sizeof(uint32_t));
    }
    p.member[pg][s & (kPageSlots - 1)] = i;
}

std::byte* Store::pool_append(Pool& p, uint32_t s) {
    if (p.count == p.cap) {
        uint32_t nc = p.cap ? p.cap * 2 : 64;
        if (p.elem) p.data = static_cast<std::byte*>(grow_array(p.data, p.data_reserved, size_t(p.count) * p.elem, size_t(nc) * p.elem, 64));
        p.owner = static_cast<Id*>(grow_array(p.owner, p.owner_reserved, size_t(p.count) * sizeof(Id), size_t(nc) * sizeof(Id), 16));
        p.owner_slot = static_cast<uint32_t*>(grow_array(p.owner_slot, p.owner_slot_reserved, size_t(p.count) * 4, size_t(nc) * 4, 16));
        p.dirty = static_cast<uint64_t*>(arena->realloc(p.dirty, size_t(nc / 64) * sizeof(uint64_t)));
        std::memset(p.dirty + p.cap / 64, 0, size_t(nc / 64 - p.cap / 64) * sizeof(uint64_t));
        size_t os = (p.cap / 64 + 63) / 64, ns = (nc / 64 + 63) / 64;
        p.summary = static_cast<uint64_t*>(arena->realloc(p.summary, ns * sizeof(uint64_t)));
        std::memset(p.summary + os, 0, (ns - os) * sizeof(uint64_t));
        p.cap = nc;
    }
    uint32_t i = p.count++;
    p.owner[i] = id_at(s);
    p.owner_slot[i] = s;
    p.dirty[i >> 6] &= ~(uint64_t(1) << (i & 63));
    pool_set_index(p, s, i + 1);
    return p.elem ? p.data + size_t(i) * p.elem : nullptr;
}

void Store::pool_remove(Pool& p, uint32_t i) {
    uint32_t last = p.count - 1;
    uint32_t gone = p.owner_slot[i];
    if (i != last) {
        if (p.elem) std::memcpy(p.data + size_t(i) * p.elem, p.data + size_t(last) * p.elem, p.elem);
        p.owner[i] = p.owner[last];
        p.owner_slot[i] = p.owner_slot[last];
        if (get_bit(p.dirty, last)) mark_bit(p.dirty, p.summary, i);
        else p.dirty[i >> 6] &= ~(uint64_t(1) << (i & 63));
        pool_set_index(p, p.owner_slot[i], i + 1);
    }
    p.dirty[last >> 6] &= ~(uint64_t(1) << (last & 63));
    p.count = last;
    pool_set_index(p, gone, 0);
}

void Store::attach(uint32_t s, uint32_t parent) {
    Link& pk = link_at(parent);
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
    Link& k = link_at(s);
    k.parent = parent;
    k.idx = uint32_t(v.n);
    v.push(arena, s);
    ++links_version;
}

void Store::detach(uint32_t s) {
    Link& k = link_at(s);
    Link& pk = link_at(k.parent);
    Vec<uint32_t>& v = kid_lists[pk.kids];
    uint32_t last = v[v.n - 1];
    v[k.idx] = last;
    link_at(last).idx = k.idx;
    v.pop();
    if (!v.n) {
        v.free(arena);
        free_kid_lists.push(arena, pk.kids);
        pk.kids = 0;
    }
    k.parent = 0;
    k.idx = 0;
    ++links_version;
}

bool Store::set_parent(Handle h, Handle parent) {
    uint32_t s = slot_of(h);
    if (!s) return false;
    uint32_t ps = parent.id ? slot_of(parent) : 0;
    if (parent.id && (!ps || ps == s)) return false;
    Link& k = link_at(s);
    if (k.parent == ps) return true;
    // Only an element with children can become its own ancestor.
    if (ps && k.kids)
        for (uint32_t a = ps; a; a = link_at(a).parent)
            if (a == s) return false;
    if (k.parent) detach(s);
    if (ps) attach(s, ps);
    push_log(Op::Parent, id_at(s), kNoType, parent.id);
    return true;
}

Id Store::copy(Id src, Id parent, Id root) {
    if (!alive(src)) return Id{};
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
        const Table& st = tables[loc_at(ss).table];
        std::vector<TypeId> comps(st.types, st.types + st.ntypes);
        if (link_at(ss).nsparse)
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
