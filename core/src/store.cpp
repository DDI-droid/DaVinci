#include "davinci/store.hpp"

#include <xxhash.h>

#include <algorithm>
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

Store* Store::create(Arena* a, uint16_t device) {
    Store* s = a->make<Store>();
    s->arena = a;
    s->device = device;
    s->ensure_stride(64);
    s->ensure_table_cap(16);
    s->tables.push(a, Table{});
    s->kid_lists.push(a, Vec<Id>{});
    uint32_t empty = s->table_for(nullptr, 0);
    DV_CHECK(empty == 1, "store: empty table must be table 1");
    return s;
}

TypeId Store::register_type(const TypeDesc& d) {
    uint64_t h = XXH3_64bits(d.name.data(), d.name.size());
    uint64_t lh = layout_hash(d);
    uint32_t found;
    auto same = [&](uint32_t t) { return types[t].name.view() == d.name && types[t].version == d.version; };
    if (type_by_name.find(h, same, found)) {
        const TypeInfo& had = types[found];
        DV_CHECK(had.layout_hash == lh, "type %s v%u registered again with a different layout", d.name.c_str(), d.version);
        DV_CHECK(had.storage == d.storage && (had.flags & ~uint32_t(kTypeTag)) == (d.flags & ~uint32_t(kTypeTag)),
                 "type %s was registered earlier with different storage or flags; register it explicitly before first use", d.name.c_str());
        return found;
    }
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
    for (const FieldDesc& f : d.fields) ti.fields.push(arena, FieldInfo{Str::make(arena, f.name), f.offset, f.size, f.count, f.kind});
    if (d.storage == Storage::Sparse) {
        Pool p;
        p.type = id;
        p.elem = d.size;
        ti.pool = int32_t(pools.n);
        pools.push(arena, p);
    }
    auto latest = [&](uint32_t t) { return types[t].name.view() == d.name && types[t].next_version == kNoType; };
    uint32_t prev;
    bool has_prev = type_by_name.find(h, latest, prev);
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
    auto latest = [&](uint32_t t) { return types[t].name.view() == name && types[t].next_version == kNoType; };
    return type_by_name.find(h, latest, found) ? found : kNoType;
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
    size_t ow = t.cap / 64, nw = nc / 64;
    for (uint32_t i = 0; i < t.ntypes; ++i) {
        Column& c = t.cols[i];
        if (c.elem) c.data = static_cast<std::byte*>(arena->realloc(c.data, size_t(nc) * c.elem, 64));
        c.dirty = static_cast<uint64_t*>(arena->realloc(c.dirty, nw * sizeof(uint64_t)));
        std::memset(c.dirty + ow, 0, (nw - ow) * sizeof(uint64_t));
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
            uint64_t m = uint64_t(1) << (row & 63);
            if (get_bit(c.dirty, last)) c.dirty[row >> 6] |= m;
            else c.dirty[row >> 6] &= ~m;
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
            set_bit(dc.dirty, drow);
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
    uint64_t p = id.counter() >> kPageBits;
    if (p >= dd.pages.n) {
        dd.pages.resize(arena, p + 1, nullptr);
        dd.live.resize(arena, p + 1, 0);
    }
    if (!dd.pages[p]) {
        dd.pages[p] = static_cast<RecPage*>(arena->alloc(sizeof(RecPage), 64));
        std::memset(static_cast<void*>(dd.pages[p]), 0, sizeof(RecPage));
    }
    if (id.counter() >= dd.next_counter) dd.next_counter = id.counter() + 1;
    return &dd.pages[p]->loc[id.counter() & kPageMask];
}

void Store::free_rec(Id id) {
    DeviceDir& dd = devices[id.device()];
    uint64_t p = id.counter() >> kPageBits;
    if (--dd.live[p] == 0 && (p + 1) * kPageSize <= dd.next_counter) {
        arena->free(dd.pages[p]);
        dd.pages[p] = nullptr;
    }
}

Id Store::new_id() {
    if (device >= devices.n) devices.resize(arena, size_t(device) + 1, DeviceDir{});
    DeviceDir& dd = devices[device];
    DV_CHECK(dd.next_counter <= Id::kCounterMask, "store: device %u ran out of ids", device);
    return Id(device, dd.next_counter++);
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
    ++devices[id.device()].live[id.counter() >> kPageBits];
    ++live;
    Table& tb = tables[table];
    for (uint32_t i = 0; i < tb.ntypes; ++i) {
        Column& c = tb.cols[i];
        if (!c.elem) continue;
        std::memset(c.data + size_t(l->row) * c.elem, 0, c.elem);
        set_bit(c.dirty, l->row);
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
        }
        v.free(arena);
        free_kid_lists.push(arena, k->kids);
        k->kids = 0;
    }
    Id parent = k->parent;
    if (k->parent) detach(k);
    if (k->nsparse)
        for (size_t i = 0; i < pools.n; ++i) {
            int32_t* slot = pool_slot(pools[i], id, false);
            if (!slot || *slot < 0) continue;
            pool_remove_slot(pools[i], slot);
            push_log(Op::Remove, id, pools[i].type);
        }
    uint32_t table = l->table;
    table_remove_row(l->table, l->row);
    l->table = 0;
    --live;
    push_log(Op::Destroy, id, table, parent);
    free_rec(id);
}

void Store::destroy_tree(Id id) {
    std::vector<Id> order{id};
    for (size_t i = 0; i < order.size(); ++i)
        for (Id c : kids(order[i])) order.push_back(c);
    for (size_t i = order.size(); i-- > 0;) destroy(order[i]);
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
        int32_t* slot = pool_slot(p, id, true);
        bool had = *slot >= 0;
        std::byte* d = had ? (p.elem ? p.data + size_t(*slot) * p.elem : nullptr) : pool_append(p, id, slot);
        if (!had) {
            ++link(id)->nsparse;
            push_log(Op::Add, id, t);
        }
        if (!p.elem) return tag_dummy;
        if (value) std::memcpy(d, value, p.elem);
        else if (!had) std::memset(d, 0, p.elem);
        set_bit(p.dirty, uint32_t(*slot));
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
    set_bit(c.dirty, l->row);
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
        int32_t* slot = pool_slot(p, id, false);
        if (!slot || *slot < 0) return;
        pool_remove_slot(p, slot);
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
        int32_t* s = pool_slot(p, id, false);
        if (!s || *s < 0) return;
        set_bit(p.dirty, uint32_t(*s));
        p.dirty_flag = 1;
        any_dirty = 1;
        return;
    }
    int16_t ci = col_index[size_t(l->table) * stride + t];
    if (ci < 0) return;
    Table& tb = tables[l->table];
    set_bit(tb.cols[ci].dirty, l->row);
    tb.cols[ci].dirty_flag = 1;
    tb.dirty_flag = 1;
    any_dirty = 1;
}

int32_t* Store::pool_slot(Pool& p, Id id, bool create) {
    uint16_t d = id.device();
    if (d >= p.index.n) {
        if (!create) return nullptr;
        p.index.resize(arena, size_t(d) + 1, Vec<int32_t*>{});
    }
    Vec<int32_t*>& pages = p.index[d];
    uint64_t pg = id.counter() >> kPageBits;
    if (pg >= pages.n) {
        if (!create) return nullptr;
        pages.resize(arena, pg + 1, nullptr);
    }
    if (!pages[pg]) {
        if (!create) return nullptr;
        pages[pg] = static_cast<int32_t*>(arena->alloc(kPageSize * sizeof(int32_t)));
        std::memset(pages[pg], 0xFF, kPageSize * sizeof(int32_t));
    }
    return &pages[pg][id.counter() & kPageMask];
}

std::byte* Store::pool_append(Pool& p, Id id, int32_t* slot) {
    if (p.count == p.cap) {
        uint32_t nc = p.cap ? p.cap * 2 : 64;
        if (p.elem) p.data = static_cast<std::byte*>(arena->realloc(p.data, size_t(nc) * p.elem, 64));
        p.owner = static_cast<Id*>(arena->realloc(p.owner, size_t(nc) * sizeof(Id)));
        p.dirty = static_cast<uint64_t*>(arena->realloc(p.dirty, size_t(nc / 64) * sizeof(uint64_t)));
        std::memset(p.dirty + p.cap / 64, 0, size_t(nc / 64 - p.cap / 64) * sizeof(uint64_t));
        p.cap = nc;
    }
    uint32_t s = p.count++;
    p.owner[s] = id;
    p.dirty[s >> 6] &= ~(uint64_t(1) << (s & 63));
    *slot = int32_t(s);
    return p.elem ? p.data + size_t(s) * p.elem : nullptr;
}

void Store::pool_remove_slot(Pool& p, int32_t* slot) {
    uint32_t s = uint32_t(*slot), last = p.count - 1;
    if (s != last) {
        if (p.elem) std::memcpy(p.data + size_t(s) * p.elem, p.data + size_t(last) * p.elem, p.elem);
        Id moved = p.owner[last];
        p.owner[s] = moved;
        uint64_t m = uint64_t(1) << (s & 63);
        if (get_bit(p.dirty, last)) p.dirty[s >> 6] |= m;
        else p.dirty[s >> 6] &= ~m;
        *pool_slot(p, moved, false) = int32_t(s);
    }
    p.dirty[last >> 6] &= ~(uint64_t(1) << (last & 63));
    p.count = last;
    *slot = -1;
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
            void* d = add(n, t, v);
            if (!meta[t].size) continue;
            for (const FieldInfo& f : types[t].fields) {
                if (f.kind != Scalar::Id) continue;
                for (uint32_t k = 0; k < f.count; ++k) {
                    Id* field = reinterpret_cast<Id*>(static_cast<std::byte*>(d) + f.offset + k * sizeof(Id));
                    *field = mapped(*field);
                }
            }
        }
    }
    return fresh[0];
}

void Store::push_log(Op op, Id id, TypeId t, Id other) { log.push(arena, StructOp{op, t, id, other}); }

} // namespace dv
