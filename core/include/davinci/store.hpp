#pragma once
#include <algorithm>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "davinci/containers.hpp"
#include "davinci/reflect.hpp"

namespace dv {

enum class Storage : uint8_t { Table, Sparse };

enum TypeFlag : uint32_t {
    kTypeTag = 1,
    kTypeNoSync = 2,
    kTypeNoSave = 4,
    kTypeNoCopy = 16,
    // A layout whose reshape failed: kept so numbering stays stable, never bound, linked or sent.
    kTypeDead = 32,
};

// How a payload field's payload reaches iPads: pulled when drawn, pushed to holders that cannot have it, or on request.
enum class Delivery : uint8_t { Pulled = 0, Pushed = 1, OnRequest = 2 };

struct FieldInfo {
    Str name;
    uint32_t offset = 0, size = 0, count = 1;
    Scalar kind = Scalar::Bytes;
    Delivery delivery = Delivery::Pulled;
};

struct TypeInfo {
    Str name;
    Str source;
    uint32_t version = 1, size = 0, align = 1, flags = 0;
    Storage storage = Storage::Table;
    int32_t pool = -1;
    uint64_t layout_hash = 0;
    Vec<FieldInfo> fields;
    Vec<std::byte> defaults;
    TypeId next_version = kNoType;
    // The registry revision of the last change to this entry that is not a new layout.
    uint64_t revision = 0;
};

struct FieldDesc {
    std::string name;
    uint32_t offset = 0, size = 0, count = 1;
    Scalar kind = Scalar::Bytes;
    Delivery delivery = Delivery::Pulled;
};

struct TypeDesc {
    std::string name;
    uint32_t version = 1, size = 0, align = 1, flags = 0;
    Storage storage = Storage::Table;
    std::vector<FieldDesc> fields;
    std::string source;
    // Value of a default-constructed element, used for fields a reshape adds; empty means zeros.
    std::vector<std::byte> defaults;
};

struct Column {
    std::byte* data = nullptr;
    uint64_t* dirty = nullptr;
    uint64_t* summary = nullptr;
    uint32_t elem = 0;
    uint32_t dirty_flag = 0;
};

struct Table {
    TypeId* types = nullptr;
    Column* cols = nullptr;
    Id* ids = nullptr;
    uint32_t ntypes = 0, rows = 0, cap = 0, dirty_flag = 0;
    uint64_t key_hash = 0;
    HashIndex add_edges, remove_edges;
};

// Per-device tables indexed by counter grow in segments that never move; segment k holds 4096 << k ids.
constexpr int kSegBits = 12;
constexpr int kMaxSegs = 37;
constexpr uint64_t seg_cap(uint32_t nsegs) { return ((uint64_t(1) << nsegs) - 1) << kSegBits; }
DV_INLINE uint32_t seg_of(uint64_t counter, uint64_t& off) {
    uint64_t x = counter + (uint64_t(1) << kSegBits);
    uint32_t k = uint32_t(63 - __builtin_clzll(x)) - kSegBits;
    off = x - (uint64_t(1) << (k + kSegBits));
    return k;
}

// Records are released in ranges of this many ids once every id in the range is dead.
constexpr int kRangeBits = 12;
constexpr uint64_t kRangeIds = uint64_t(1) << kRangeBits;

// Dense per-device tables for the node; a hash table keyed by id for an iPad, whose memory follows what it holds.
enum class RecordIndex : uint8_t { Dense, Hashed };

DV_INLINE uint64_t mix_id(uint64_t x) {
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ull;
    x ^= x >> 32;
    return x;
}

// Open addressing with linear probing over keys that are never 0, kept at most half full.
template <class E> struct IdTable {
    E* tab = nullptr;
    uint64_t cap = 0, count = 0;
    DV_INLINE E* find(uint64_t key) const {
        if (!cap || !key) return nullptr;
        for (uint64_t m = cap - 1, i = mix_id(key) & m;; i = (i + 1) & m) {
            if (tab[i].key == key) return tab + i;
            if (!tab[i].key) return nullptr;
        }
    }
    E* insert(Arena* a, uint64_t key);
    void erase(Arena* a, E* e);
    void rehash(Arena* a, uint64_t ncap);
};

// One device's sparse membership in a pool: slot + 1 by counter, 0 when absent.
struct SlotDir {
    uint32_t* slot[kMaxSegs] = {};
    uint64_t cap = 0;
    uint32_t nsegs = 0;
};

struct SlotEntry {
    uint64_t key = 0;
    uint32_t slot = 0, pad = 0;
};

struct Pool {
    TypeId type = kNoType;
    uint32_t elem = 0, count = 0, cap = 0, dirty_flag = 0;
    std::byte* data = nullptr;
    Id* owner = nullptr;
    uint64_t* dirty = nullptr;
    uint64_t* summary = nullptr;
    Vec<SlotDir> index;
    IdTable<SlotEntry> hashed;
};

// Where an element's row is: read on every lookup by id, so kept apart from everything else.
struct Loc {
    uint32_t table = 0, row = 0;
};

// The rest of an element's record: parent, place in the parent's child list, child list, sparse count.
struct Link {
    Id parent;
    uint32_t idx = 0, kids = 0, nsparse = 0, pad = 0;
};

// One device's records by counter: the device selects this, the counter indexes a segment.
struct DeviceDir {
    Loc* loc[kMaxSegs] = {};
    Link* link[kMaxSegs] = {};
    uint32_t* live[kMaxSegs] = {};
    uint64_t cap = 0;
    uint64_t next_counter = 1;
    uint32_t nsegs = 0;
};

struct RecEntry {
    uint64_t key = 0;
    Loc loc;
    Link link;
};

// A child left without its parent when the parent was deleted.
struct Orphan {
    Id child, parent;
};

DV_INLINE void mark_bit(uint64_t* bits, uint64_t* summary, uint32_t i) {
    bits[i >> 6] |= uint64_t(1) << (i & 63);
    summary[i >> 12] |= uint64_t(1) << ((i >> 6) & 63);
}

inline void mark_range(uint64_t* bits, uint64_t* summary, uint32_t from, uint32_t n) {
    for (uint32_t i = from, end = from + n; i < end;) {
        uint32_t w = i >> 6, b = i & 63, take = std::min<uint32_t>(64 - b, end - i);
        bits[w] |= (take == 64 ? ~uint64_t(0) : ((uint64_t(1) << take) - 1)) << b;
        summary[w >> 6] |= uint64_t(1) << (w & 63);
        i += take;
    }
}

inline void mark_all(uint64_t* bits, uint64_t* summary, uint32_t n) {
    uint32_t full = n / 64, words = (n + 63) / 64;
    for (uint32_t i = 0; i < full; ++i) bits[i] = ~uint64_t(0);
    if (n & 63) bits[full] |= (uint64_t(1) << (n & 63)) - 1;
    for (uint32_t i = 0; i < words / 64; ++i) summary[i] = ~uint64_t(0);
    if (words & 63) summary[words / 64] |= (uint64_t(1) << (words & 63)) - 1;
}

enum class Op : uint8_t { Create, Destroy, Add, Remove, Parent };

// Create/Destroy: type is the table, other the parent. Add/Remove: type is the component. Parent: other is the new parent.
struct StructOp {
    Op op;
    TypeId type;
    Id id;
    Id other;
};

struct TypeMeta {
    uint32_t size;
    int32_t pool;
};

// The board's data, entirely inside one Arena; structural changes and change marks come from one thread.
struct Store {
    Arena* arena = nullptr;
    RecordIndex index = RecordIndex::Dense;
    uint16_t device = 0;
    uint64_t step = 0;
    uint64_t live = 0;
    uint32_t any_dirty = 0;
    // Device numbers the node has handed out; never goes down.
    uint32_t next_device = 1;

    Vec<TypeInfo> types;
    Vec<TypeMeta> meta;
    HashIndex type_by_name;
    StableVec<Table> tables;
    HashIndex table_by_key;
    StableVec<Pool> pools;
    Vec<DeviceDir> devices;
    IdTable<RecEntry> records;
    std::byte** col_base = nullptr;
    int16_t* col_index = nullptr;
    uint32_t stride = 0, table_cap = 0;
    Vec<StructOp> log;
    Vec<Orphan> orphans;
    Vec<Vec<Id>> kid_lists;
    Vec<uint32_t> free_kid_lists;
    std::byte tag_dummy[16] = {};

    static Store* create(Arena* a, uint16_t device, RecordIndex index = RecordIndex::Dense);

    TypeId register_type(const TypeDesc& d);
    TypeId find_type(std::string_view name) const;
    const TypeInfo& type(TypeId t) const { return types[t]; }
    size_t type_count() const { return types.n; }
    // Sets how payloads of a type's field are delivered; the registry revision rises so peers and the saver hear of it.
    void set_delivery(TypeId t, std::string_view field, Delivery d);
    // Takes the field deliveries of an entry the registry owner sent.
    void adopt_deliveries(TypeId t, const TypeDesc& d);
    uint64_t registry_revision = 0;
    TypeId latest_version(TypeId t) const {
        while (t < types.n && types[t].next_version != kNoType) t = types[t].next_version;
        return t;
    }

    // Type numbers on the wire are the board's; a world that follows the board maps them to its own numbering.
    bool wire_mapped = false;
    Vec<TypeId> wire_of, local_of;
    DV_INLINE TypeId to_wire(TypeId t) const { return !wire_mapped ? t : t < wire_of.n ? wire_of.data[t] : kNoType; }
    DV_INLINE TypeId from_wire(TypeId t) const { return !wire_mapped ? t : t < local_of.n ? local_of.data[t] : kNoType; }
    void map_wire(TypeId local, TypeId wire);

    Id new_id();
    Id create(Id parent = {});
    bool create_with_id(Id id, Id parent = {});
    // Creates an element directly in a table (from table_for), components zeroed and marked changed.
    Id create_in(uint32_t table, Id parent = {});
    bool create_in_with_id(Id id, uint32_t table, Id parent = {});
    // Deletes one element; its children stay, without a parent, and are listed in `orphans`.
    void destroy(Id id);
    template <class F> void drain_orphans(F&& f) {
        for (size_t i = 0; i < orphans.n; ++i) f(orphans.data[i]);
        orphans.clear();
    }
    // The next counter of each device, for saving; restoring only ever raises them.
    void set_next_counter(uint16_t device, uint64_t next);
    uint64_t next_counter(uint16_t device) const { return device < devices.n ? devices[device].next_counter : 1; }

    // Record pointers stay valid until the next element is created or deleted.
    DV_INLINE Loc* loc(Id id) const {
        if (index == RecordIndex::Hashed) {
            RecEntry* e = records.find(id.v);
            return e ? &e->loc : nullptr;
        }
        uint16_t d = id.device();
        if (DV_UNLIKELY(d >= devices.n)) return nullptr;
        const DeviceDir& dd = devices.data[d];
        uint64_t c = id.counter(), off;
        if (DV_UNLIKELY(c >= dd.cap)) return nullptr;
        uint32_t k = seg_of(c, off);
        return dd.loc[k] + off;
    }
    DV_INLINE Link* link(Id id) const {
        if (index == RecordIndex::Hashed) {
            RecEntry* e = records.find(id.v);
            return e ? &e->link : nullptr;
        }
        uint16_t d = id.device();
        if (DV_UNLIKELY(d >= devices.n)) return nullptr;
        const DeviceDir& dd = devices.data[d];
        uint64_t c = id.counter(), off;
        if (DV_UNLIKELY(c >= dd.cap)) return nullptr;
        uint32_t k = seg_of(c, off);
        return dd.link[k] + off;
    }
    DV_INLINE bool alive(Id id) const {
        Loc* l = loc(id);
        return l && l->table;
    }
    Id parent(Id id) const {
        Loc* l = loc(id);
        return l && l->table ? link(id)->parent : Id{};
    }

    // Table components resolve through col_base in one lookup; sparse and absent types take the slow path.
    DV_INLINE void* get(Id id, TypeId t) const {
        Loc* l = loc(id);
        if (DV_UNLIKELY(!l || t >= stride)) return nullptr;
        std::byte* b = col_base[size_t(l->table) * stride + t];
        if (DV_LIKELY(b != nullptr)) return b + size_t(l->row) * meta.data[t].size;
        return get_sparse(id, l, t);
    }
    void* get_sparse(Id id, const Loc* l, TypeId t) const {
        if (!l->table || t >= meta.n || meta.data[t].pool < 0) return nullptr;
        return pool_get(pools[size_t(meta.data[t].pool)], id);
    }
    bool has(Id id, TypeId t) const { return get(id, t) != nullptr; }

    void* add(Id id, TypeId t, const void* value);
    void remove(Id id, TypeId t);
    void mark(Id id, TypeId t);

    bool set_parent(Id id, Id parent);
    // The children, in no fixed order; valid until the hierarchy next changes.
    std::span<const Id> kids(Id id) const {
        Link* l = link(id);
        if (!l || !l->kids) return {};
        const Vec<Id>& v = kid_lists.data[l->kids];
        return {v.data, v.n};
    }
    // Visits children last to first, so f may unlink or delete the child it is given; the record is looked up again each time.
    template <class F> void children(Id id, F&& f) const {
        Link* first = link(id);
        for (size_t i = first && first->kids ? kid_lists.data[first->kids].n : 0; i-- > 0;) {
            Link* l = link(id);
            if (!l || !l->kids) return;
            const Vec<Id>& v = kid_lists.data[l->kids];
            if (i < v.n) f(Id(v.data[i]));
        }
    }

    Id copy(Id src, Id parent, Id root = {});

    // Calls f(id, type, value) for every component changed since the last drain, then clears the marks.
    template <class F> void drain_changes(F&& f);
    template <class F> void drain_log(F&& f) {
        for (size_t i = 0; i < log.n; ++i) f(log.data[i]);
        if (log.cap > kLogKeep) log.free(arena);
        else log.clear();
    }
    static constexpr size_t kLogKeep = 1 << 16;

    // The element's slot in a pool, or -1.
    DV_INLINE int32_t pool_index(const Pool& p, Id id) const {
        if (index == RecordIndex::Hashed) {
            SlotEntry* e = p.hashed.find(id.v);
            return e ? int32_t(e->slot) - 1 : -1;
        }
        uint16_t d = id.device();
        if (d >= p.index.n) return -1;
        const SlotDir& sd = p.index.data[d];
        uint64_t c = id.counter(), off;
        if (c >= sd.cap) return -1;
        uint32_t k = seg_of(c, off);
        return int32_t(sd.slot[k][off]) - 1;
    }
    DV_INLINE void* pool_get(const Pool& p, Id id) const {
        int32_t s = pool_index(p, id);
        if (s < 0) return nullptr;
        return p.elem ? p.data + size_t(s) * p.elem : const_cast<std::byte*>(tag_dummy);
    }

    uint32_t table_for(const TypeId* sorted, uint32_t n);
    uint32_t table_with(uint32_t from, TypeId add);
    uint32_t table_without(uint32_t from, TypeId rem);
    bool table_has(uint32_t table, TypeId t) const { return t < stride && col_index[size_t(table) * stride + t] >= 0; }

    Loc* ensure_rec(Id id);
    void free_rec(Id id);
    void grow_records(DeviceDir& dd, uint64_t need);
    void discard_range(uint16_t device, uint64_t range);
    void ensure_stride(uint32_t ntypes);
    void ensure_table_cap(uint32_t n);
    void refresh_bases(uint32_t table);
    void table_reserve(Table& t, uint32_t rows);
    uint32_t table_push(uint32_t table, Id id);
    void table_remove_row(uint32_t table, uint32_t row);
    void move_row(Id id, Loc* l, uint32_t to);
    uint32_t* dense_slot(Pool& p, Id id, bool create);
    void pool_set_index(Pool& p, Id id, uint32_t slot);
    void pool_drop_index(Pool& p, Id id);
    std::byte* pool_append(Pool& p, Id id);
    void pool_remove(Pool& p, uint32_t slot);
    void attach(Id id, Link* l, Id parent);
    void detach(Link* l);
    void push_log(Op op, Id id, TypeId t = kNoType, Id other = {});
};

static inline bool get_bit(const uint64_t* bits, uint32_t i) { return bits[i >> 6] >> (i & 63) & 1; }

template <class F> void Store::drain_changes(F&& f) {
    if (!any_dirty) return;
    any_dirty = 0;
    auto drain = [&](uint64_t* bits, uint64_t* summary, uint32_t n, auto&& each) {
        for (uint32_t sw = 0, nsw = (n + 4095) / 4096; sw < nsw; ++sw) {
            uint64_t words = summary[sw];
            summary[sw] = 0;
            while (words) {
                uint32_t w = sw * 64 + uint32_t(__builtin_ctzll(words));
                words &= words - 1;
                uint64_t b = bits[w];
                bits[w] = 0;
                while (b) {
                    uint32_t i = w * 64 + uint32_t(__builtin_ctzll(b));
                    b &= b - 1;
                    if (i < n) each(i);
                }
            }
        }
    };
    for (size_t ti = 1; ti < tables.n; ++ti) {
        Table& t = tables[ti];
        if (!t.dirty_flag) continue;
        t.dirty_flag = 0;
        for (uint32_t c = 0; c < t.ntypes; ++c) {
            Column& col = t.cols[c];
            if (!col.dirty_flag) continue;
            col.dirty_flag = 0;
            drain(col.dirty, col.summary, t.rows, [&](uint32_t row) { f(t.ids[row], t.types[c], col.elem ? col.data + size_t(row) * col.elem : nullptr); });
        }
    }
    for (size_t pi = 0; pi < pools.n; ++pi) {
        Pool& p = pools[pi];
        if (!p.dirty_flag) continue;
        p.dirty_flag = 0;
        drain(p.dirty, p.summary, p.count, [&](uint32_t s) { f(p.owner[s], p.type, p.elem ? p.data + size_t(s) * p.elem : nullptr); });
    }
}

uint64_t layout_hash(const TypeDesc& d);
// Converts a value between two layouts by field name: same names kept, new fields keep dst, removed fields dropped.
bool convert_by_name(const TypeInfo& from, const void* src, const TypeInfo& to, void* dst);

template <class T> TypeDesc describe(std::string name = {}, Storage storage = Storage::Table) {
    static_assert(kComponentOk<T>, "components must be trivially copyable, standard layout");
    TypeDesc d;
    d.storage = storage;
    if constexpr (HasReflect<T>::value) {
        d.name = name.empty() ? std::string(Reflect<T>::name) : name;
        if constexpr (Reflect<T>::tag) {
            d.size = 0;
            d.align = 1;
            d.flags |= kTypeTag;
        } else {
            d.size = sizeof(T);
            d.align = alignof(T);
        }
        struct Sink : FieldSink {
            std::vector<FieldDesc>* out;
            void field(const std::string& n, uint32_t off, uint32_t size, Scalar kind, uint32_t count) override {
                out->push_back({n, off, size, count, kind});
            }
        } sink;
        sink.out = &d.fields;
        Reflect<T>::fields(sink, "", 0);
        for (FieldDesc& f : d.fields)
            if (int mode = Deliveries<T>::of(f.name); mode >= 0 && f.kind == Scalar::Hash128) f.delivery = Delivery(mode);
        if constexpr (!Reflect<T>::tag && std::is_default_constructible_v<T>) {
            T v{};
            d.defaults.resize(sizeof(T));
            std::memcpy(d.defaults.data(), &v, sizeof(T));
        }
    } else {
        DV_CHECK(!name.empty(), "a component without DV_FIELDS needs a name");
        d.name = name;
        d.size = std::is_empty_v<T> ? 0 : sizeof(T);
        d.align = alignof(T);
        if (std::is_empty_v<T>) d.flags |= kTypeTag;
        else d.fields.push_back({"bytes", 0, uint32_t(sizeof(T)), 1, Scalar::Bytes});
    }
    return d;
}

} // namespace dv
