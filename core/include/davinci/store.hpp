#pragma once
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
    kTypeRetired = 8,
    // Not carried over when an element is copied (e.g. who owns the original).
    kTypeNoCopy = 16,
};

struct FieldInfo {
    Str name;
    uint32_t offset = 0, size = 0, count = 1;
    Scalar kind = Scalar::Bytes;
};

struct TypeInfo {
    Str name;
    Str source;
    uint32_t version = 1, size = 0, align = 1, flags = 0;
    Storage storage = Storage::Table;
    int32_t pool = -1;
    uint64_t layout_hash = 0;
    Vec<FieldInfo> fields;
    TypeId next_version = kNoType;
};

struct FieldDesc {
    std::string name;
    uint32_t offset = 0, size = 0, count = 1;
    Scalar kind = Scalar::Bytes;
};

struct TypeDesc {
    std::string name;
    uint32_t version = 1, size = 0, align = 1, flags = 0;
    Storage storage = Storage::Table;
    std::vector<FieldDesc> fields;
    std::string source;
};

struct Column {
    std::byte* data = nullptr;
    uint64_t* dirty = nullptr;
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

struct Pool {
    TypeId type = kNoType;
    uint32_t elem = 0, count = 0, cap = 0, dirty_flag = 0;
    std::byte* data = nullptr;
    Id* owner = nullptr;
    uint64_t* dirty = nullptr;
    Vec<Vec<int32_t*>> index;
};

constexpr int kPageBits = 12;
constexpr uint64_t kPageSize = uint64_t(1) << kPageBits;
constexpr uint64_t kPageMask = kPageSize - 1;

// Where an element's row is: read on every lookup by id, so kept apart from everything else.
struct Loc {
    uint32_t table = 0, row = 0;
};

// The rest of an element's record: its parent, its place in the parent's child list, its child list, sparse count.
struct Link {
    Id parent;
    uint32_t idx = 0, kids = 0, nsparse = 0, pad = 0;
};

// Records for 4096 consecutive ids of one device, hot locations first.
struct RecPage {
    Loc loc[kPageSize];
    Link link[kPageSize];
};

struct DeviceDir {
    Vec<RecPage*> pages;
    Vec<uint32_t> live;
    uint64_t next_counter = 1;
};

enum class Op : uint8_t { Create, Destroy, Add, Remove, Parent };

// Create: `type` is the table the element starts in (its initial components), `other` its parent.
// Destroy: `type` is the table it was last in, `other` its parent; its sparse components are logged as Removes.
// Add/Remove: `type` is the component. Parent: `other` is the new parent (none if orphaned).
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

// The board's data. Lives entirely inside one Arena, so the main process and the board's agent process can share it.
// Single-threaded for structural changes and change marks; component values of distinct rows may be written in
// parallel, with their marks set afterwards from one thread.
struct Store {
    Arena* arena = nullptr;
    uint16_t device = 0;
    uint64_t step = 0;
    uint64_t live = 0;
    uint32_t any_dirty = 0;

    Vec<TypeInfo> types;
    Vec<TypeMeta> meta;
    HashIndex type_by_name;
    StableVec<Table> tables;
    HashIndex table_by_key;
    StableVec<Pool> pools;
    Vec<DeviceDir> devices;
    std::byte** col_base = nullptr;
    int16_t* col_index = nullptr;
    uint32_t stride = 0, table_cap = 0;
    Vec<StructOp> log;
    Vec<Vec<Id>> kid_lists;
    Vec<uint32_t> free_kid_lists;
    std::byte tag_dummy[16] = {};

    static Store* create(Arena* a, uint16_t device);

    TypeId register_type(const TypeDesc& d);
    TypeId find_type(std::string_view name) const;
    const TypeInfo& type(TypeId t) const { return types[t]; }
    size_t type_count() const { return types.n; }

    Id new_id();
    Id create(Id parent = {});
    bool create_with_id(Id id, Id parent = {});
    // Creates an element directly in a table (from table_for), components zeroed and marked changed.
    Id create_in(uint32_t table, Id parent = {});
    bool create_in_with_id(Id id, uint32_t table, Id parent = {});
    void destroy(Id id);
    void destroy_tree(Id id);

    DV_INLINE RecPage* page_of(Id id) const {
        uint16_t d = id.device();
        if (DV_UNLIKELY(d >= devices.n)) return nullptr;
        const DeviceDir& dd = devices.data[d];
        uint64_t p = id.counter() >> kPageBits;
        if (DV_UNLIKELY(p >= dd.pages.n)) return nullptr;
        return dd.pages.data[p];
    }
    DV_INLINE Loc* loc(Id id) const {
        RecPage* p = page_of(id);
        return p ? &p->loc[id.counter() & kPageMask] : nullptr;
    }
    DV_INLINE Link* link(Id id) const {
        RecPage* p = page_of(id);
        return p ? &p->link[id.counter() & kPageMask] : nullptr;
    }
    DV_INLINE bool alive(Id id) const {
        Loc* l = loc(id);
        return l && l->table;
    }
    Id parent(Id id) const {
        Loc* l = loc(id);
        return l && l->table ? link(id)->parent : Id{};
    }

    // A column base is non-null exactly when the element's table holds the type (tags point at tag_dummy), so a table
    // component costs one lookup; sparse and absent types take the slow path.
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
    // The children, in no fixed order (removal swaps the last child in); valid until the hierarchy next changes.
    // Drawing order comes from Placement::layer, never from this list.
    std::span<const Id> kids(Id id) const {
        Link* l = link(id);
        if (!l || !l->kids) return {};
        const Vec<Id>& v = kid_lists.data[l->kids];
        return {v.data, v.n};
    }
    // Visits children last to first, so f may unlink or delete the child it is given.
    template <class F> void children(Id id, F&& f) const {
        Link* l = link(id);
        if (!l) return;
        for (size_t i = l->kids ? kid_lists.data[l->kids].n : 0; i-- > 0;) {
            if (!l->kids) return;
            const Vec<Id>& v = kid_lists.data[l->kids];
            if (i < v.n) f(v.data[i]);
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

    DV_INLINE void* pool_get(const Pool& p, Id id) const {
        uint16_t d = id.device();
        if (d >= p.index.n) return nullptr;
        const Vec<int32_t*>& pages = p.index.data[d];
        uint64_t pg = id.counter() >> kPageBits;
        if (pg >= pages.n || !pages.data[pg]) return nullptr;
        int32_t s = pages.data[pg][id.counter() & kPageMask];
        if (s < 0) return nullptr;
        return p.elem ? p.data + size_t(s) * p.elem : const_cast<std::byte*>(tag_dummy);
    }

    uint32_t table_for(const TypeId* sorted, uint32_t n);
    uint32_t table_with(uint32_t from, TypeId add);
    uint32_t table_without(uint32_t from, TypeId rem);
    bool table_has(uint32_t table, TypeId t) const { return t < stride && col_index[size_t(table) * stride + t] >= 0; }

    Loc* ensure_rec(Id id);
    void free_rec(Id id);
    void ensure_stride(uint32_t ntypes);
    void ensure_table_cap(uint32_t n);
    void refresh_bases(uint32_t table);
    void table_reserve(Table& t, uint32_t rows);
    uint32_t table_push(uint32_t table, Id id);
    void table_remove_row(uint32_t table, uint32_t row);
    void move_row(Id id, Loc* l, uint32_t to);
    int32_t* pool_slot(Pool& p, Id id, bool create);
    std::byte* pool_append(Pool& p, Id id, int32_t* slot);
    void pool_remove_slot(Pool& p, int32_t* slot);
    void attach(Id id, Link* l, Id parent);
    void detach(Link* l);
    void push_log(Op op, Id id, TypeId t = kNoType, Id other = {});
};

static inline void set_bit(uint64_t* bits, uint32_t i) { bits[i >> 6] |= uint64_t(1) << (i & 63); }
static inline bool get_bit(const uint64_t* bits, uint32_t i) { return bits[i >> 6] >> (i & 63) & 1; }

template <class F> void Store::drain_changes(F&& f) {
    if (!any_dirty) return;
    any_dirty = 0;
    for (size_t ti = 1; ti < tables.n; ++ti) {
        Table& t = tables[ti];
        if (!t.dirty_flag) continue;
        t.dirty_flag = 0;
        for (uint32_t c = 0; c < t.ntypes; ++c) {
            Column& col = t.cols[c];
            if (!col.dirty_flag) continue;
            col.dirty_flag = 0;
            uint32_t words = (t.rows + 63) / 64;
            for (uint32_t w = 0; w < words; ++w) {
                uint64_t bits = col.dirty[w];
                if (!bits) continue;
                col.dirty[w] = 0;
                while (bits) {
                    uint32_t row = w * 64 + uint32_t(__builtin_ctzll(bits));
                    bits &= bits - 1;
                    if (row < t.rows) f(t.ids[row], t.types[c], col.elem ? col.data + size_t(row) * col.elem : nullptr);
                }
            }
        }
    }
    for (size_t pi = 0; pi < pools.n; ++pi) {
        Pool& p = pools[pi];
        if (!p.dirty_flag) continue;
        p.dirty_flag = 0;
        uint32_t words = (p.count + 63) / 64;
        for (uint32_t w = 0; w < words; ++w) {
            uint64_t bits = p.dirty[w];
            if (!bits) continue;
            p.dirty[w] = 0;
            while (bits) {
                uint32_t s = w * 64 + uint32_t(__builtin_ctzll(bits));
                bits &= bits - 1;
                if (s < p.count) f(p.owner[s], p.type, p.elem ? p.data + size_t(s) * p.elem : nullptr);
            }
        }
    }
}

uint64_t layout_hash(const TypeDesc& d);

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
