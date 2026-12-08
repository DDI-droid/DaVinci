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
template <class E> E* IdTable<E>::insert(Arena* a, uint64_t key) {
    if ((count + 1) * 2 > cap) rehash(a, cap ? cap * 2 : 64);
    uint64_t m = cap - 1, i = mix_id(key) & m;
    while (tab[i].key) i = (i + 1) & m;
    tab[i] = E{};
    tab[i].key = key;
    ++count;
    return tab + i;
}

// Backward-shift deletion keeps every probe chain unbroken without tombstones.
template <class E> void IdTable<E>::erase(Arena* a, E* e) {
    uint64_t m = cap - 1, i = uint64_t(e - tab), j = i;
    for (;;) {
        j = (j + 1) & m;
        if (!tab[j].key) break;
        uint64_t k = mix_id(tab[j].key) & m;
        bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
        if (stays) continue;
        tab[i] = tab[j];
        i = j;
    }
    tab[i].key = 0;
    --count;
    if (cap > 64 && count * 8 < cap) rehash(a, cap / 2);
}

template <class E> void IdTable<E>::rehash(Arena* a, uint64_t ncap) {
    E* old = tab;
    uint64_t ocap = cap;
    tab = static_cast<E*>(a->alloc(ncap * sizeof(E), 64));
    for (uint64_t i = 0; i < ncap; ++i) tab[i].key = 0;
    cap = ncap;
    uint64_t m = ncap - 1;
    for (uint64_t i = 0; i < ocap; ++i) {
        if (!old[i].key) continue;
        uint64_t k = mix_id(old[i].key) & m;
        while (tab[k].key) k = (k + 1) & m;
        tab[k] = old[i];
    }
    if (old) a->free(old);
}

template struct IdTable<RecEntry>;
template struct IdTable<SlotEntry>;

Store* Store::create(Arena* a, uint16_t device, RecordIndex index) {
    Store* s = a->make<Store>();
    s->arena = a;
    s->index = index;
    s->device = device;
    s->ensure_stride(64);
    s->ensure_table_cap(16);
    s->tables.push(a, Table{});
    s->kid_lists.push(a, Vec<Id>{});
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

void Store::table_reserve(Table& t, uint32_t rows) {
    if (rows <= t.cap) return;
    uint32_t nc = t.cap ? t.cap : 64;
    while (nc < rows) nc *= 2;
    t.ids = static_cast<Id*>(arena->realloc(t.ids, size_t(nc) * sizeof(Id)));
    size_t ow = t.cap / 64, nw = nc / 64, os = (ow + 63) / 64, ns = (nw + 63) / 64;
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        Column& c = t.cols[i];
        if (c.elem) c.data = static_cast<std::byte*>(arena->realloc(c.data, size_t(nc) * c.elem, 64));
        c.dirty = static_cast<uint64_t*>(arena->realloc(c.dirty, nw * sizeof(uint64_t)));
        std::memset(c.dirty + ow, 0, (nw - ow) * sizeof(uint64_t));
        c.summary = static_cast<uint64_t*>(arena->realloc(c.summary, ns * sizeof(uint64_t)));
        std::memset(c.summary + os, 0, (ns - os) * sizeof(uint64_t));
    }
    t.cap = nc;
}

uint32_t Store::table_push(uint32_t ti, Id id) {
    Table& t = tables[ti];
    if (t.rows == t.cap) {
        table_reserve(t, t.rows + 1);
        refresh_bases(ti);
    }
    uint32_t row = t.rows++;
    t.ids[row] = id;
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
        Id moved = t.ids[last];
        t.ids[row] = moved;
        loc(moved)->row = row;
    }
    uint64_t clear = ~(uint64_t(1) << (last & 63));
    for (uint32_t i = 0; i < t.ntypes; ++i) t.cols[i].dirty[last >> 6] &= clear;
    t.rows = last;
}

void Store::move_row(Id id, Loc* l, uint32_t to) {
    uint32_t from = l->table, srow = l->row;
    uint32_t drow = table_push(to, id);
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
    l->table = to;
    l->row = drow;
}

Loc* Store::ensure_rec(Id id) {
    uint16_t d = id.device();
    if (d >= devices.n) devices.resize(arena, size_t(d) + 1, DeviceDir{});
    DeviceDir& dd = devices[d];
    uint64_t c = id.counter();
    if (c >= dd.next_counter) dd.next_counter = c + 1;
    if (index == RecordIndex::Hashed) {
        RecEntry* e = records.find(id.v);
        return e ? &e->loc : &records.insert(arena, id.v)->loc;
    }
    if (c >= dd.cap) grow_records(dd, c + 1);
    return loc(id);
}

// New segments are added; existing ones never move, so growth never copies the id history.
void Store::grow_records(DeviceDir& dd, uint64_t need) {
    constexpr size_t kPage = 4096;
    while (dd.cap < need) {
        uint32_t k = dd.nsegs;
        DV_CHECK(k < kMaxSegs, "store: id counter out of range");
        uint64_t n = uint64_t(kRangeIds) << k;
        dd.loc[k] = static_cast<Loc*>(arena->alloc(n * sizeof(Loc), kPage));
        dd.link[k] = static_cast<Link*>(arena->alloc(n * sizeof(Link), kPage));
        dd.live[k] = static_cast<uint32_t*>(arena->alloc((n / kRangeIds) * sizeof(uint32_t)));
        arena->zero(dd.loc[k], n * sizeof(Loc));
        arena->zero(dd.link[k], n * sizeof(Link));
        std::memset(dd.live[k], 0, (n / kRangeIds) * sizeof(uint32_t));
        dd.nsegs = k + 1;
        dd.cap = seg_cap(dd.nsegs);
    }
}

// A dead range is never touched again (ids are not reused), so its records and pool slots give back their memory.
void Store::discard_range(uint16_t d, uint64_t r) {
    Id first(d, r << kRangeBits);
    arena->discard(loc(first), kRangeIds * sizeof(Loc));
    arena->discard(link(first), kRangeIds * sizeof(Link));
    for (size_t i = 0; i < pools.n; ++i) {
        Pool& p = pools[i];
        if (d >= p.index.n || first.counter() >= p.index[d].cap) continue;
        uint64_t off;
        uint32_t k = seg_of(first.counter(), off);
        arena->discard(p.index[d].slot[k] + off, kRangeIds * sizeof(uint32_t));
    }
}

void Store::free_rec(Id id) {
    if (index == RecordIndex::Hashed) {
        if (RecEntry* e = records.find(id.v)) records.erase(arena, e);
        return;
    }
    DeviceDir& dd = devices[id.device()];
    uint64_t off;
    uint32_t k = seg_of(id.counter(), off);
    uint64_t r = id.counter() >> kRangeBits;
    if (--dd.live[k][off >> kRangeBits] == 0 && (r + 1) * kRangeIds <= dd.next_counter) discard_range(id.device(), r);
}

Id Store::new_id() {
    if (device >= devices.n) devices.resize(arena, size_t(device) + 1, DeviceDir{});
    DeviceDir& dd = devices[device];
    DV_CHECK(dd.next_counter <= Id::kCounterMask, "store: device %u ran out of ids", device);
    return Id(device, dd.next_counter++);
}

void Store::set_next_counter(uint16_t d, uint64_t next) {
    if (d >= devices.n) devices.resize(arena, size_t(d) + 1, DeviceDir{});
    if (next > devices[d].next_counter) devices[d].next_counter = next;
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
    Loc* l = ensure_rec(id);
    if (l->table) return false;
    *link(id) = Link{};
    l->table = table;
    l->row = table_push(table, id);
    if (index == RecordIndex::Dense) {
        uint64_t off;
        uint32_t k = seg_of(id.counter(), off);
        ++devices[id.device()].live[k][off >> kRangeBits];
    }
    ++live;
    Table& tb = tables[table];
    for (uint32_t i = 0; i < tb.ntypes; ++i) {
        Column& c = tb.cols[i];
        if (!c.elem) continue;
        std::memset(c.data + size_t(l->row) * c.elem, 0, c.elem);
        mark_bit(c.dirty, c.summary, l->row);
        c.dirty_flag = 1;
    }
    if (tb.ntypes) {
        tb.dirty_flag = 1;
        any_dirty = 1;
    }
    // A new element has no children, so no parent but itself can close a cycle.
    if (parent == id || (parent && !alive(parent))) parent = Id{};
    if (parent) attach(id, link(id), parent);
    push_log(Op::Create, id, table, parent);
    return true;
}

void Store::destroy(Id id) {
    Loc* l = loc(id);
    if (!l || !l->table) return;
    Link* k = link(id);
    if (k->kids) {
        Vec<Id>& v = kid_lists[k->kids];
        for (size_t i = 0; i < v.n; ++i) {
            Link* ck = link(v[i]);
            ck->parent = Id{};
            ck->idx = 0;
            push_log(Op::Parent, v[i]);
            orphans.push(arena, Orphan{v[i], id});
        }
        v.free(arena);
        free_kid_lists.push(arena, k->kids);
        k->kids = 0;
    }
    Id parent = k->parent;
    if (k->parent) detach(k);
    if (k->nsparse)
        for (size_t i = 0; i < pools.n; ++i) {
            int32_t slot = pool_index(pools[i], id);
            if (slot < 0) continue;
            pool_remove(pools[i], uint32_t(slot));
            push_log(Op::Remove, id, pools[i].type);
        }
    uint32_t table = l->table;
    table_remove_row(l->table, l->row);
    l->table = 0;
    --live;
    push_log(Op::Destroy, id, table, parent);
    free_rec(id);
}

void* Store::add(Id id, TypeId t, const void* value) {
    Loc* l = loc(id);
    DV_CHECK(l && l->table, "store: add to a dead element");
    DV_CHECK(t < meta.n, "store: unknown type %u", t);
    const TypeMeta m = meta[t];
    TempValue tmp;
    if (value && m.size && arena->owns(value)) value = tmp.hold(value, m.size);
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t slot = pool_index(p, id);
        bool had = slot >= 0;
        std::byte* d = had ? (p.elem ? p.data + size_t(slot) * p.elem : nullptr) : pool_append(p, id);
        if (!had) {
            slot = int32_t(p.count - 1);
            ++link(id)->nsparse;
            push_log(Op::Add, id, t);
        }
        if (!p.elem) return tag_dummy;
        if (value) std::memcpy(d, value, p.elem);
        else if (!had) std::memset(d, 0, p.elem);
        mark_bit(p.dirty, p.summary, uint32_t(slot));
        p.dirty_flag = 1;
        any_dirty = 1;
        return d;
    }
    bool had = table_has(l->table, t);
    if (!had) move_row(id, l, table_with(l->table, t));
    Table& tb = tables[l->table];
    Column& c = tb.cols[col_index[size_t(l->table) * stride + t]];
    if (!had) push_log(Op::Add, id, t);
    if (!c.elem) return tag_dummy;
    std::byte* d = c.data + size_t(l->row) * c.elem;
    if (value) std::memcpy(d, value, c.elem);
    else if (!had) std::memset(d, 0, c.elem);
    mark_bit(c.dirty, c.summary, l->row);
    c.dirty_flag = 1;
    tb.dirty_flag = 1;
    any_dirty = 1;
    return d;
}

void Store::remove(Id id, TypeId t) {
    Loc* l = loc(id);
    if (!l || !l->table || t >= meta.n) return;
    const TypeMeta m = meta[t];
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t slot = pool_index(p, id);
        if (slot < 0) return;
        pool_remove(p, uint32_t(slot));
        --link(id)->nsparse;
        push_log(Op::Remove, id, t);
        return;
    }
    if (!table_has(l->table, t)) return;
    move_row(id, l, table_without(l->table, t));
    push_log(Op::Remove, id, t);
}

void Store::mark(Id id, TypeId t) {
    Loc* l = loc(id);
    if (!l || !l->table || t >= meta.n) return;
    const TypeMeta m = meta[t];
    if (!m.size) return;
    if (m.pool >= 0) {
        Pool& p = pools[m.pool];
        int32_t s = pool_index(p, id);
        if (s < 0) return;
        mark_bit(p.dirty, p.summary, uint32_t(s));
        p.dirty_flag = 1;
        any_dirty = 1;
        return;
    }
    int16_t ci = col_index[size_t(l->table) * stride + t];
    if (ci < 0) return;
    Table& tb = tables[l->table];
    mark_bit(tb.cols[ci].dirty, tb.cols[ci].summary, l->row);
    tb.cols[ci].dirty_flag = 1;
    tb.dirty_flag = 1;
    any_dirty = 1;
}

uint32_t* Store::dense_slot(Pool& p, Id id, bool create) {
    uint16_t d = id.device();
    if (d >= p.index.n) {
        if (!create) return nullptr;
        p.index.resize(arena, size_t(d) + 1, SlotDir{});
    }
    SlotDir& sd = p.index[d];
    uint64_t c = id.counter(), off;
    while (c >= sd.cap) {
        if (!create) return nullptr;
        uint32_t k = sd.nsegs;
        DV_CHECK(k < kMaxSegs, "store: id counter out of range");
        uint64_t n = uint64_t(kRangeIds) << k;
        sd.slot[k] = static_cast<uint32_t*>(arena->alloc(n * sizeof(uint32_t), 4096));
        arena->zero(sd.slot[k], n * sizeof(uint32_t));
        sd.nsegs = k + 1;
        sd.cap = seg_cap(sd.nsegs);
    }
    uint32_t k = seg_of(c, off);
    return sd.slot[k] + off;
}

void Store::pool_set_index(Pool& p, Id id, uint32_t slot) {
    if (index == RecordIndex::Hashed) {
        SlotEntry* e = p.hashed.find(id.v);
        if (!e) e = p.hashed.insert(arena, id.v);
        e->slot = slot + 1;
        return;
    }
    *dense_slot(p, id, true) = slot + 1;
}

void Store::pool_drop_index(Pool& p, Id id) {
    if (index == RecordIndex::Hashed) {
        if (SlotEntry* e = p.hashed.find(id.v)) p.hashed.erase(arena, e);
        return;
    }
    if (uint32_t* s = dense_slot(p, id, false)) *s = 0;
}

std::byte* Store::pool_append(Pool& p, Id id) {
    if (p.count == p.cap) {
        uint32_t nc = p.cap ? p.cap * 2 : 64;
        if (p.elem) p.data = static_cast<std::byte*>(arena->realloc(p.data, size_t(nc) * p.elem, 64));
        p.owner = static_cast<Id*>(arena->realloc(p.owner, size_t(nc) * sizeof(Id)));
        p.dirty = static_cast<uint64_t*>(arena->realloc(p.dirty, size_t(nc / 64) * sizeof(uint64_t)));
        std::memset(p.dirty + p.cap / 64, 0, size_t(nc / 64 - p.cap / 64) * sizeof(uint64_t));
        size_t os = (p.cap / 64 + 63) / 64, ns = (nc / 64 + 63) / 64;
        p.summary = static_cast<uint64_t*>(arena->realloc(p.summary, ns * sizeof(uint64_t)));
        std::memset(p.summary + os, 0, (ns - os) * sizeof(uint64_t));
        p.cap = nc;
    }
    uint32_t s = p.count++;
    p.owner[s] = id;
    p.dirty[s >> 6] &= ~(uint64_t(1) << (s & 63));
    pool_set_index(p, id, s);
    return p.elem ? p.data + size_t(s) * p.elem : nullptr;
}

void Store::pool_remove(Pool& p, uint32_t s) {
    uint32_t last = p.count - 1;
    Id gone = p.owner[s];
    if (s != last) {
        if (p.elem) std::memcpy(p.data + size_t(s) * p.elem, p.data + size_t(last) * p.elem, p.elem);
        Id moved = p.owner[last];
        p.owner[s] = moved;
        if (get_bit(p.dirty, last)) mark_bit(p.dirty, p.summary, s);
        else p.dirty[s >> 6] &= ~(uint64_t(1) << (s & 63));
        pool_set_index(p, moved, s);
    }
    p.dirty[last >> 6] &= ~(uint64_t(1) << (last & 63));
    p.count = last;
    pool_drop_index(p, gone);
}

void Store::attach(Id id, Link* k, Id parent) {
    Link* pk = link(parent);
    if (!pk->kids) {
        if (free_kid_lists.n) {
            pk->kids = free_kid_lists.back();
            free_kid_lists.pop();
        } else {
            pk->kids = uint32_t(kid_lists.n);
            kid_lists.push(arena, Vec<Id>{});
        }
    }
    Vec<Id>& v = kid_lists[pk->kids];
    k->parent = parent;
    k->idx = uint32_t(v.n);
    v.push(arena, id);
}

void Store::detach(Link* k) {
    Link* pk = link(k->parent);
    Vec<Id>& v = kid_lists[pk->kids];
    uint32_t i = k->idx;
    Id last = v[v.n - 1];
    v[i] = last;
    link(last)->idx = i;
    v.pop();
    if (!v.n) {
        v.free(arena);
        free_kid_lists.push(arena, pk->kids);
        pk->kids = 0;
    }
    k->parent = Id{};
    k->idx = 0;
}

bool Store::set_parent(Id id, Id parent) {
    Loc* l = loc(id);
    if (!l || !l->table) return false;
    Link* k = link(id);
    if (k->parent == parent) return true;
    if (parent) {
        if (!alive(parent) || parent == id) return false;
        // Only an element with children can become its own ancestor.
        if (k->kids)
            for (Id a = parent; a; a = link(a)->parent)
                if (a == id) return false;
    }
    if (k->parent) detach(k);
    if (parent) attach(id, k, parent);
    push_log(Op::Parent, id, kNoType, parent);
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
        Id p = i == 0 ? parent : mapped(link(s)->parent);
        create_with_id(n, p);
        Loc* sl = loc(s);
        std::vector<TypeId> comps(tables[sl->table].types, tables[sl->table].types + tables[sl->table].ntypes);
        if (link(s)->nsparse)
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

} // namespace dv
