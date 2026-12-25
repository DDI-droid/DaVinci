#pragma once
#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "davinci/containers.hpp"
#include "davinci/reflect.hpp"
#include "davinci/steady.hpp"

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


// A growing array is a heap block while small, then a reserved range (its size kept here, 0 in the heap).
struct Column {
    std::byte* data = nullptr;
    uint64_t* dirty = nullptr;
    uint32_t elem = 0;
    uint64_t reserved = 0;
};

// A give-back either finished its work or stopped where the step's budget ran out.
enum class Released : uint8_t { Done, Short };

// An element's place in the tree, kept with its row: its parent's slot, its place in the parent's child list, its own child list.
struct Link {
    uint32_t parent = 0, idx = 0, kids = 0;
};

// How far the range-backed arrays of a table or pool are written, and the give-back of their pages above that.
struct Tail {
    // Most entries written since pages last went back.
    uint32_t high = 0;
    // Most entries held after the step the give-back was queued in.
    uint32_t peak = 0;
    // Every page below `ready` entries is counted in; pages below `back_to` entries may have gone back.
    uint32_t ready = UINT32_MAX, back_to = 0;
    // Some array sits in a range; a give-back is queued, since step `since`.
    uint32_t ranged = 0, queued = 0;
    uint64_t since = 0;
    // The array a give-back reached and how far down that array it went, in bytes.
    uint32_t array = 0;
    uint64_t cut = 0;
};

struct Table {
    TypeId* types = nullptr;
    Column* cols = nullptr;
    Id* ids = nullptr;
    Link* links = nullptr;
    uint64_t ids_reserved = 0, links_reserved = 0;
    uint32_t ntypes = 0, rows = 0, cap = 0;
    // The block of each 1024 rows.
    Vec<uint32_t> blocks;
    uint64_t key_hash = 0;
    HashIndex add_edges, remove_edges;
    Tail tail;
};

// Ids made one after another share a run: 256 local slots side by side, one for each id. Runs are reused lowest first.
constexpr uint32_t kRunBits = 8;
constexpr uint32_t kRunSlots = 1u << kRunBits;
constexpr uint64_t kRunMask = kRunSlots - 1;
constexpr uint32_t kPageBits = 12;
constexpr uint32_t kPageSlots = 1u << kPageBits;

// The first id of a run, or kFree, and how many of its ids are alive. Run 0 is never used, so slot 0 means none.
struct Run {
    static constexpr uint64_t kFree = ~uint64_t(0);
    uint64_t first = kFree;
    uint32_t live = 0;
};

// The 16 runs of 4096 ids made one after another: where each one's places are, and its number. A run with nothing alive leads to zeros.
struct IdSpan {
    static constexpr uint32_t kBits = 4, kRuns = 1u << kBits;
    uint32_t* places[kRuns];
    uint32_t run[kRuns];
    uint32_t used;
    static DV_INLINE uint32_t run_in(Id id) { return uint32_t(id.v >> kRunBits) & (kRuns - 1); }
    static DV_INLINE uint64_t key(Id id) { return (id.v >> (kRunBits + kBits)) + 1; }
};

// An element as queries and child lists hand it out: its id.
struct Handle {
    Id id;
    constexpr Handle() = default;
    constexpr Handle(Id i) : id(i) {}
    constexpr operator Id() const { return id; }
};

// Where an element's row is.
struct Loc {
    uint32_t table = 0, row = 0;
};

// Tables take rows in blocks of 1024 numbered across the store, so a place holds a row of any table in 32 bits: its block above, the
// row in it below, and between them how many sparse components the element has, 7 standing for more too. No table has block 0.
constexpr uint32_t kRowBits = 10;
constexpr uint32_t kBlockRows = 1u << kRowBits;
constexpr uint32_t kRowMask = kBlockRows - 1;
constexpr uint32_t kOneSparse = 1u << kRowBits;
constexpr uint32_t kSparseMask = 7 * kOneSparse;
constexpr uint32_t kBlockShift = kRowBits + 3;

// A block's table, the first of the table's rows in it, and the links of those rows.
struct RowBlock {
    uint32_t table = 0, row = 0;
    Link* links = nullptr;
};

// One type by block: its values, a bit for each that changed, and which blocks have such bits. A block whose table lacks the
// type has no values.
struct TypeBlocks {
    std::byte** values = nullptr;
    uint64_t** dirty = nullptr;
    bool* changed = nullptr;
    uint64_t size = 0;
};

// The place of each slot's row, 0 when the slot is free.
struct RecPage {
    uint32_t place[kPageSlots];
};

// Index + 1 of each slot's value in a pool, 0 when the slot's element is not a member.
struct MemberPage {
    uint32_t at[kPageSlots];
};

// Pages that go back together: runs or members in use, when they last went empty, and whether they went back or wait.
struct PageUnit {
    uint32_t used = 0;
    uint8_t given_back = 0, queued = 0;
    uint64_t empty_since = 0;
};

// Fixed pages indexed by slot in 2 MB ranges; a unit of them that went back leaves the directory, so nothing reads it.
template <class P, bool HugePages, uint32_t UnitPages> struct SlotPages {
    static constexpr uint32_t kGroupPages = uint32_t(Arena::kHuge / sizeof(P));
    static constexpr uint32_t kUnitPages = UnitPages;
    static constexpr size_t kUnitBytes = size_t(UnitPages) * sizeof(P);
    static constexpr bool kHugePages = HugePages;
    Vec<P*> at;
    // The range of each 2 MB group of pages.
    Vec<std::byte*> bases;
    Vec<PageUnit> units;
    DV_INLINE P* get(uint32_t pg) const { return pg < at.n ? at.data[pg] : nullptr; }
    std::byte* address(uint32_t pg) const { return bases.data[pg / kGroupPages] + size_t(pg % kGroupPages) * sizeof(P); }
};
// Dense records take huge pages and go back a range at a time; sparse memberships keep small pages and go back singly.
using RecPages = SlotPages<RecPage, true, uint32_t(Arena::kHuge / sizeof(RecPage))>;
using MemberPages = SlotPages<MemberPage, false, 1>;

// An id table entry: a span of ids and where it is; no address marks an entry gone from a table being drained.
struct IdEntry {
    using Key = uint64_t;
    static constexpr bool kPlain = true;
    uint64_t key;
    IdSpan* span;
    static bool empty(const IdEntry& e) { return !e.key; }
    static bool full(const IdEntry& e) { return e.span; }
    static uint64_t key_of(const IdEntry& e) { return e.key; }
    // Spans come one after another, and a multiply by the golden ratio spreads those evenly.
    static DV_INLINE uint64_t hash(uint64_t k) { return (k * 0x9E3779B97F4A7C15ull) >> 32; }
    void make(uint64_t k, IdSpan* s) {
        key = k;
        span = s;
    }
    static void transfer(IdEntry& to, const IdEntry& from) { to = from; }
    static void bury(IdEntry& e) { e.span = nullptr; }
    static void destroy(IdEntry& e) { e = {}; }
    static void shift(IdEntry& to, IdEntry& from) {
        to = from;
        from = {};
    }
};

// Spans of ids by key: SteadyCore over arena tables, whose dropped tables wait their idle steps and go back within a budget.
struct IdSpans : SteadyCore<IdEntry> {
    using Entry = IdEntry;
    // On an idle step a bucket moved costs this many bytes of the give-back budget, about the same time.
    static constexpr size_t kMoveCharge = 128;
    // Changes as of the last idle-step check.
    uint64_t changes_seen = 0;
    // A large table a resize dropped, the step it was dropped in, and how much of it has gone back.
    struct Dropped {
        Entry* t;
        size_t bytes, done;
        uint64_t step;
    };
    static constexpr uint64_t kUnstamped = ~uint64_t(0);
    Fifo<Dropped> dropped;
    // What an id with nothing alive near it finds: a span whose places are all zero.
    IdSpan* none = nullptr;

    // Makes the first table; nothing is looked up before.
    void start(Arena* a);
    // Nearly every key stands in its own bucket, so that one is looked at first.
    DV_INLINE IdSpan& find(uint64_t key) const {
        const Entry& e = tab[Entry::hash(key) & (cap - 1)];
        return DV_LIKELY(e.key == key) ? *e.span : search(key);
    }
    void insert(Arena* a, uint64_t key, IdSpan* span);
    void erase(Arena* a, uint64_t key);
    // Gives back, oldest first, tables dropped `wait` steps before `now`, in huge pages within the budget.
    Released release_dropped(Arena* a, uint64_t now, uint64_t wait, size_t& budget);
    // On a step with no changes, moves a resize on, or starts a shrink, within the budget.
    Released settle(Arena* a, size_t& budget);

    // SteadyCore's tables from the arena: ranges for large ones, a waiting dropped table reused first.
    struct Tables {
        Arena* a;
        IdSpans& spans;
        Entry* make(uint64_t n);
        Entry* reuse(uint64_t n) { return spans.take_dropped(n); }
        void drop(Entry* t, uint64_t n);
    };

private:
    [[gnu::pure, gnu::cold, gnu::noinline]] IdSpan& search(uint64_t key) const;
    Entry* take_dropped(uint64_t cap);
};

constexpr uint64_t bit_of(uint32_t i) { return uint64_t(1) << (i & 63); }
inline bool marked(const uint64_t* marks, uint32_t i) { return marks[i >> 6] >> (i & 63) & 1; }
inline void unmark(uint64_t* marks, uint32_t i) { marks[i >> 6] &= ~bit_of(i); }

// Where a value is marked changed: its own bit, and the 1024 values it is among.
struct ChangeMark {
    uint64_t* word;
    uint64_t bit;
    bool* block;
    DV_INLINE void set() const {
        *word |= bit;
        *block = true;
    }
};

// A value written since the marks were last settled: its type, and its place, or its index in the type's pool. Types of its own tell
// the compiler that noting a write changes no number a loop of writes reads.
struct NotedWrite {
    char32_t type, at;
};

// A sparse component's values; membership is found by the element's slot, in pages made when first used.
struct Pool {
    TypeId type = kNoType;
    uint32_t elem = 0, count = 0, cap = 0;
    std::byte* data = nullptr;
    Id* owner = nullptr;
    uint64_t data_reserved = 0, owner_reserved = 0;
    // As in a table, a bit for each value that changed, and which blocks of 1024 have such bits.
    uint64_t* dirty = nullptr;
    bool* changed = nullptr;
    MemberPages member;
    Tail tail;
    DV_INLINE ChangeMark mark(uint32_t i) const { return {dirty + (i >> 6), bit_of(i), changed + (i >> kRowBits)}; }
};

// Memory that went unused at `step`: a unit of record or membership pages, or the arrays of a table or pool.
struct Idle {
    enum Kind : uint32_t { Records, Members, TableTail, PoolTail };
    Kind kind;
    uint32_t owner, unit;
    uint64_t step;
};

// A child left without its parent when the parent was deleted.
struct Orphan {
    Id child, parent;
};

// Copies a value; the sizes components usually have become a move or two.
DV_INLINE void copy_value(std::byte* to, const void* from, size_t n) {
    switch (n) {
    case 4: std::memcpy(to, from, 4); return;
    case 8: std::memcpy(to, from, 8); return;
    case 16: std::memcpy(to, from, 16); return;
    case 24: std::memcpy(to, from, 24); return;
    case 32: std::memcpy(to, from, 32); return;
    default: std::memcpy(to, from, n);
    }
}

// Marks the first n.
inline void mark_first(uint64_t* marks, uint32_t n) {
    std::fill_n(marks, n / 64, ~uint64_t(0));
    if (n & 63) marks[n / 64] |= bit_of(n) - 1;
}

enum class Op : uint8_t { Create, Destroy, Add, Remove, Parent };

// Create/Destroy: type is the table, other the parent. Add/Remove: type is the component. Parent: other is the new parent.
struct StructOp {
    Op op;
    TypeId type;
    Id id;
    Id other;
};

// A component of an element being made; without data it starts as zeros.
struct ComponentValue {
    TypeId type;
    const void* data;
};

struct TypeMeta {
    uint32_t size;
    int32_t pool;
};

struct Store;

// An element's children as handles, in no fixed order; kept past a change to the hierarchy, it ends instead of yielding.
struct Kids {
    const Store* s = nullptr;
    const uint32_t* list = nullptr;
    uint32_t n = 0;
    uint64_t version = 0;
    struct It {
        const Kids* k;
        uint32_t i;
        // Asked right after `!=` has seen that the range still holds.
        Handle operator*() const;
        It& operator++() {
            ++i;
            return *this;
        }
        bool operator!=(const It& o) const { return i != o.i && k->current(); }
    };
    It begin() const { return {this, 0}; }
    It end() const { return {this, n}; }
    bool current() const;
    bool empty() const { return !n || !current(); }
    size_t size() const { return current() ? n : 0; }
};

// The board's data, entirely inside one Arena; structural changes and change marks come from one thread.
struct Store {
    Arena* arena = nullptr;
    uint16_t device = 0;
    uint64_t step = 0;
    bool any_dirty = false;
    // Device numbers the node has handed out; never goes down.
    uint32_t next_device = 1;

    Vec<TypeInfo> types;
    Vec<TypeMeta> meta;
    HashIndex type_by_name;
    StableVec<Table> tables;
    HashIndex table_by_key;
    StableVec<Pool> pools;
    RecPages pages;
    Vec<Run> runs;
    LowBits free_runs;
    // The way from an id to its run, and the zeros a run with nothing alive leads to.
    IdSpans spans;
    uint32_t* no_places = nullptr;
    Vec<RowBlock> blocks;
    Vec<uint32_t> free_blocks;
    // By type + 1, so kNoType comes first, which nothing has. The arrays of every type a table has are as long as block_cap; the
    // other types share one of nothing.
    Vec<TypeBlocks> by_type;
    uint32_t block_cap = 0;
    std::byte** no_values = nullptr;
    Link no_link;
    // Memory that went unused, in step order, waiting for give_back; at most one entry per unit, table or pool.
    Fifo<Idle> idle;
    // The next counter of each device; restoring and receiving only ever raise it.
    Vec<uint64_t> next_counters;
    int16_t* col_index = nullptr;
    uint32_t stride = 0, table_cap = 0;
    Vec<StructOp> log;
    Vec<Orphan> orphans;
    Vec<Vec<uint32_t>> kid_lists;
    Vec<uint32_t> free_kid_lists;
    // Rises with every change to a child list or a slot's owner, so a kept Kids range can tell it is stale.
    uint64_t links_version = 0;
    std::byte tag_dummy[16] = {};
    // The last values written one at a time, not marked yet.
    static constexpr uint32_t kWrites = 1024;
    uint16_t noted = 0;
    NotedWrite writes[kWrites];

    static Store* create(Arena* a, uint16_t device);

    TypeId register_type(const TypeDesc& d);
    TypeId find_type(std::string_view name) const;
    // The type of that name with exactly that layout, whichever version it is.
    TypeId find_type(std::string_view name, uint64_t layout) const;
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
    // Creates an element with these components, each named once and written where it stays; types unknown here are left out.
    bool create_with(Id id, Id parent, std::span<const ComponentValue> values);
    // Creates an element directly in a table (from table_for), components zeroed and marked changed.
    Id create_in(uint32_t table, Id parent = {});
    bool create_in_with_id(Id id, uint32_t table, Id parent = {});
    // Deletes one element; its children stay, without a parent, and are listed in `orphans`.
    void destroy(Id id);
    template <class F> void drain_orphans(F&& f) {
        for (size_t i = 0; i < orphans.n; ++i) f(orphans.data[i]);
        orphans.clear();
    }
    void set_next_counter(uint16_t device, uint64_t next);
    uint64_t next_counter(uint16_t device) const { return device < next_counters.n ? next_counters[device] : 1; }

    // The word with an id's place, 0 there when it isn't alive, and its slot: the short number its parent, children and pools know it by.
    struct Seat {
        uint32_t* place;
        uint32_t slot;
    };
    DV_INLINE Seat seat_of(Id id) const {
        const IdSpan& span = spans.find(IdSpan::key(id));
        uint32_t r = IdSpan::run_in(id), low = uint32_t(id.v & kRunMask);
        return {&span.places[r][low], span.run[r] << kRunBits | low};
    }
    // Where a live element's row is, or 0.
    DV_INLINE uint32_t place_of(Id id) const { return spans.find(IdSpan::key(id)).places[IdSpan::run_in(id)][id.v & kRunMask]; }
    // A live element's slot, or 0.
    DV_INLINE uint32_t slot_of(Id id) const {
        Seat seat = seat_of(id);
        return *seat.place ? seat.slot : 0;
    }
    DV_INLINE uint32_t& place_at(uint32_t s) const { return pages.at.data[s >> kPageBits]->place[s & (kPageSlots - 1)]; }
    DV_INLINE Id id_at(uint32_t s) const { return Id(runs.data[s >> kRunBits].first + (s & kRunMask)); }
    DV_INLINE Loc loc_of(uint32_t place) const {
        const RowBlock& b = blocks.data[place >> kBlockShift];
        return {b.table, b.row + (place & kRowMask)};
    }
    DV_INLINE Link& link_of(uint32_t place) const { return blocks.data[place >> kBlockShift].links[place & kRowMask]; }
    DV_INLINE Link& link_at(uint32_t s) const { return link_of(place_at(s)); }

    // Where a live element's row is; none when it is gone. Rows move with structural changes.
    DV_INLINE std::optional<Loc> loc(Id id) const {
        uint32_t place = place_of(id);
        return place ? std::optional<Loc>(loc_of(place)) : std::nullopt;
    }
    DV_INLINE bool alive(Id id) const { return place_of(id) != 0; }
    // Whether the element has a sparse component; it may say so of one that had seven at once.
    DV_INLINE bool may_have_sparse(Id id) const { return place_of(id) & kSparseMask; }
    DV_INLINE Id parent(Id id) const {
        uint32_t p = link_of(place_of(id)).parent;
        return p ? id_at(p) : Id{};
    }

    // For a registered type or kNoType.
    DV_INLINE TypeBlocks& type_blocks(TypeId t) const { return by_type.data[t + 1]; }
    // The value of a component in a table, of a type with this size or kNoType; null when it isn't in one or the element is gone.
    DV_INLINE std::byte* get_placed(uint32_t place, TypeId t, size_t size) const {
        std::byte* values = type_blocks(t).values[place >> kBlockShift];
        return DV_LIKELY(values != nullptr) ? values + size_t(place & kRowMask) * size : nullptr;
    }
    DV_INLINE void* get(Id id, TypeId t) const {
        if (t >= meta.n) return nullptr;
        uint32_t place = place_of(id);
        if (std::byte* v = get_placed(place, t, type_blocks(t).size); DV_LIKELY(v != nullptr)) return v;
        return place & kSparseMask ? get_sparse(id, t) : nullptr;
    }
    [[gnu::pure]] void* get_sparse(Id id, TypeId t) const;
    // Where a value in a block is marked changed.
    DV_INLINE static ChangeMark mark_in(const TypeBlocks& of, uint32_t block, uint32_t row) {
        return {of.dirty[block] + (row >> 6), bit_of(row), of.changed + block};
    }
    // Notes a write to a value that was there before. A mark is read and written back, so marking right away would make each write
    // wait until the one before knows its place, and that comes from memory.
    DV_INLINE void note(TypeId t, uint32_t at) {
        if (DV_UNLIKELY(noted == kWrites)) mark_noted();
        writes[noted++] = {char32_t(t), char32_t(at)};
    }
    // Before a row or a member moves, and before the marks are read.
    DV_INLINE void settle_marks() {
        if (noted) mark_noted();
    }
    bool has(Id id, TypeId t) const { return get(id, t) != nullptr; }

    void* add(Id id, TypeId t, const void* value);
    void remove(Id id, TypeId t);
    void mark(Id id, TypeId t);

    bool set_parent(Id id, Id parent);
    Kids kids(Id id) const {
        const Vec<uint32_t>& v = kid_lists.data[link_of(place_of(id)).kids];
        return {this, v.data, uint32_t(v.n), links_version};
    }
    // Visits, last to first, the children there when it starts that are still children when reached, so f may change anything.
    template <class F> void children(Id parent, F&& f) const {
        const Vec<uint32_t>& v = kid_lists.data[link_of(place_of(parent)).kids];
        std::vector<Id> now;
        now.reserve(v.n);
        for (size_t i = v.n; i-- > 0;) now.push_back(id_at(v.data[i]));
        for (Id c : now)
            if (this->parent(c) == parent) f(Handle(c));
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

    // The element's place in a pool, or -1.
    DV_INLINE int32_t pool_index_at(const Pool& p, uint32_t s) const {
        const MemberPage* m = p.member.get(s >> kPageBits);
        return m ? int32_t(m->at[s & (kPageSlots - 1)]) - 1 : -1;
    }
    // No pool has a member at the slot of an element that is gone.
    DV_INLINE int32_t pool_index(const Pool& p, Id id) const { return pool_index_at(p, seat_of(id).slot); }
    DV_INLINE void* pool_get_at(const Pool& p, uint32_t s) const {
        int32_t i = pool_index_at(p, s);
        if (i < 0) return nullptr;
        return p.elem ? p.data + size_t(i) * p.elem : const_cast<std::byte*>(tag_dummy);
    }
    DV_INLINE void* pool_get(const Pool& p, Id id) const { return pool_get_at(p, seat_of(id).slot); }

    uint32_t table_for(const TypeId* sorted, uint32_t n);
    uint32_t table_with(uint32_t from, TypeId add);
    uint32_t table_without(uint32_t from, TypeId rem);
    bool table_has(uint32_t table, TypeId t) const { return t < stride && col_index[size_t(table) * stride + t] >= 0; }

    // Memory unused for kIdleSteps goes back to the system.
    static constexpr uint64_t kIdleSteps = 120;
    // At most this much goes back a step, counted in whole huge pages.
    static constexpr size_t kGiveBackBytes = size_t(8) << 20;
    // At most this many waiting entries are looked at a step.
    static constexpr size_t kGiveBackLooks = size_t(1) << 16;
    // Gives back what has held nothing for kIdleSteps; called once per board step.
    void give_back();

    // The table for the components type_at(0) to type_at(n - 1); elements alike one after another find it at once.
    template <class TypeAt> DV_INLINE uint32_t table_of(uint32_t n, TypeAt&& type_at) {
        bool same = n == last_count;
        for (uint32_t i = 0; same && i < n; ++i) same = type_at(i) == last_types[i];
        if (DV_LIKELY(same)) return last_table;
        std::vector<TypeId> types(n);
        for (uint32_t i = 0; i < n; ++i) types[i] = type_at(i);
        return find_table(types);
    }
    uint32_t find_table(std::vector<TypeId> types);
    TypeId last_types[16] = {};
    uint32_t last_count = UINT32_MAX, last_table = 0;
    // The place of a new element's row, linked and logged, its components still to be written and marked; 0 when the id is taken.
    uint32_t create_row(Id id, uint32_t table, Id parent);
    // The first value of a component in a new row, zeros when none is given; false when the row's table lacks the type.
    DV_INLINE bool put_new(uint32_t place, TypeId t, const void* value, size_t size) const {
        const TypeBlocks& of = type_blocks(t);
        const uint32_t block = place >> kBlockShift, row = place & kRowMask;
        std::byte* values = of.values[block];
        if (DV_UNLIKELY(!values)) return false;
        if (!size) return true;
        if (value) copy_value(values + size_t(row) * size, value, size);
        else std::memset(values + size_t(row) * size, 0, size);
        mark_in(of, block, row).set();
        return true;
    }
    // Whether the next row makes the table's arrays move.
    DV_INLINE bool full(uint32_t table) const { return tables[table].rows == tables[table].cap; }
    // The seat for a new id; its slot is 0 when the id is taken.
    Seat take_seat(Id id);
    void free_seat(Id id, Seat seat);
    // Arrays past this size grow in a reserved range instead of being copied.
    static constexpr size_t kHeapArray = size_t(256) << 10;
    void* grow_array(void* p, uint64_t& reserved, size_t used, size_t need, size_t align);
    void ensure_stride(uint32_t ntypes);
    void ensure_table_cap(uint32_t n);
    void table_reserve(uint32_t table, uint32_t rows);
    uint32_t table_push(uint32_t table, Id id);
    void table_remove_row(uint32_t table, uint32_t row);
    void move_row(Id id, Seat seat, uint32_t to);
    // The first member of a pool in a page of slots makes the page.
    MemberPage& member_page(Pool& p, uint32_t s);
    void pool_append(Pool& p, Id id, uint32_t s);
    void pool_remove(Pool& p, uint32_t s, uint32_t i);
    void attach(uint32_t s, Link& link, uint32_t parent, Link& parent_link);
    void detach(Link& link);
    void push_log(Op op, Id id, TypeId t = kNoType, Id other = {});
    DV_NOINLINE void* add_held(Id id, TypeId t, const void* value);

private:
    DV_NOINLINE void mark_noted();
    void start_run(IdSpan& span, Id id);
    void grow_blocks();
    void own_blocks(TypeBlocks& of);
    void add_block(uint32_t table);
    void set_block(const Table& t, uint32_t k);
    template <class F> void drain_block(TypeId t, uint32_t block, F&& f);
    template <class SP> auto page_in(SP& sp, uint32_t pg);
    template <class SP> DV_INLINE void use(SP& sp, uint32_t pg) { ++sp.units.data[pg / sp.kUnitPages].used; }
    template <class SP> void unuse(SP& sp, uint32_t pg, Idle::Kind kind, uint32_t owner);
    template <class SP> Released release_unit(SP& sp, const Idle& e, size_t& budget);
    template <class T> void shrank(T& obj, Idle::Kind kind, uint32_t owner, uint32_t live);
    template <class T> Released release_tail(T& obj, uint32_t live, const Idle& e, size_t& budget);
    Released release(const Idle& e, size_t& budget);
    std::byte* new_group(bool huge_pages);
    void went_idle(Idle::Kind kind, uint32_t owner, uint32_t unit, uint64_t since);
};

inline bool Kids::current() const { return s && s->links_version == version; }
inline Handle Kids::It::operator*() const { return k->s->id_at(k->list[i]); }


// Clears the marks of a block of n values and calls f with the number of each that was marked. Marks far apart are read out first and
// the elements' ids asked for, or f would wait for each id alone; ids side by side come by themselves.
template <class F> DV_INLINE void visit_marked(uint64_t* marks, uint32_t n, const Id* ids, F&& f) {
    uint16_t rows[kBlockRows];
    uint32_t count = 0;
    for (uint32_t w = 0; w < (n + 63) / 64; ++w)
        if (marks[w])
            for (uint64_t bits = std::exchange(marks[w], 0); bits; bits &= bits - 1) rows[count++] = uint16_t(w * 64 + uint32_t(__builtin_ctzll(bits)));
    constexpr uint32_t kIdsInLine = 64 / sizeof(Id);
    if (count < n / kIdsInLine)
        for (uint32_t i = 0; i < count; ++i) __builtin_prefetch(ids + rows[i]);
    for (uint32_t i = 0; i < count; ++i) f(rows[i]);
}

// Clears the first n and calls f with the number of each that was set; there is room for a multiple of 8.
template <class F> DV_INLINE void take_blocks(bool* set, uint32_t n, F&& f) {
    for (uint32_t i = 0; i < n; i += 8) {
        uint64_t eight;
        std::memcpy(&eight, set + i, 8);
        if (!eight) continue;
        for (uint32_t k = i; k < i + 8; ++k)
            if (std::exchange(set[k], false)) f(k);
    }
}

template <class F> void Store::drain_block(TypeId t, uint32_t block, F&& f) {
    const TypeBlocks of = type_blocks(t);
    // A freed block may have gone to a table without the type, or its last rows may be gone.
    if (!of.values[block]) return;
    const Table& tb = tables[blocks.data[block].table];
    uint32_t first = blocks.data[block].row;
    if (first >= tb.rows) return;
    const Id* ids = tb.ids + first;
    std::byte* values = of.size ? of.values[block] : nullptr;
    visit_marked(of.dirty[block], std::min(tb.rows - first, kBlockRows), ids, [&](uint32_t row) { f(ids[row], t, values + row * of.size); });
}

// Marks past the last row or member are always clear.
template <class F> void Store::drain_changes(F&& f) {
    settle_marks();
    if (!any_dirty) return;
    any_dirty = false;
    for (TypeId t = 0; t < meta.n; ++t)
        if (bool* changed = type_blocks(t).changed) take_blocks(changed, uint32_t(blocks.n), [&](uint32_t block) { drain_block(t, block, f); });
    for (size_t pi = 0; pi < pools.n; ++pi) {
        Pool& p = pools[pi];
        take_blocks(p.changed, (p.count + kRowMask) >> kRowBits, [&](uint32_t block) {
            const uint32_t first = block << kRowBits;
            if (first >= p.count) return;
            const Id* owners = p.owner + first;
            std::byte* values = p.elem ? p.data + size_t(first) * p.elem : nullptr;
            visit_marked(p.dirty + first / 64, std::min(p.count - first, kBlockRows), owners, [&](uint32_t i) { f(owners[i], p.type, values + size_t(i) * p.elem); });
        });
    }
}

uint64_t layout_hash(const TypeDesc& d);
// Converts a value between two layouts by field name: same names kept, new fields keep dst, removed fields dropped.
bool convert_by_name(const TypeInfo& from, const void* src, const TypeInfo& to, void* dst);

// Layouts a compiler in this process reported for types without DV_FIELDS, found by their C++ name.
using CompiledLayout = const TypeDesc* (*)(std::string_view cxx_name);
void set_compiled_layouts(CompiledLayout find);
CompiledLayout compiled_layouts();

namespace detail {
// T's C++ name as the compiler spells it in this function's signature, such as "__dv::s3::Velocity".
template <class T> std::string_view cxx_name() {
    constexpr std::string_view kMark = "T = ";
    std::string_view f = __PRETTY_FUNCTION__;
    size_t from = f.find(kMark) + kMark.size();
    return f.substr(from, f.find_first_of(";]", from) - from);
}
} // namespace detail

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
    } else if (name.empty()) {
        CompiledLayout find = compiled_layouts();
        const TypeDesc* compiled = find ? find(detail::cxx_name<T>()) : nullptr;
        DV_CHECK(compiled, "a component without DV_FIELDS needs a name or a layout from the compiler");
        DV_CHECK(compiled->size == (std::is_empty_v<T> ? 0 : sizeof(T)), "the compiler's layout of %s is not this build's", compiled->name.c_str());
        d = *compiled;
        d.storage = storage;
    } else {
        d.name = name;
        d.size = std::is_empty_v<T> ? 0 : sizeof(T);
        d.align = alignof(T);
        if (std::is_empty_v<T>) d.flags |= kTypeTag;
        else d.fields.push_back({"bytes", 0, uint32_t(sizeof(T)), 1, Scalar::Bytes});
    }
    return d;
}

} // namespace dv
