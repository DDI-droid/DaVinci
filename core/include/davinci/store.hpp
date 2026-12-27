#pragma once
#include <algorithm>
#include <bit>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
    // Goes from its machine to the main node only while LiveSync on its entity names it; no part of what the two copies compare.
    kTypeAskedSync = 8,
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

// A run of a value's bytes that belong to no field, such as what the compiler leaves between two of them.
struct Gap {
    uint32_t offset = 0, size = 0;
};

struct TypeInfo {
    Str name;
    Str source;
    uint32_t version = 1, size = 0, align = 1, flags = 0;
    Storage storage = Storage::Table;
    int32_t pool = -1;
    uint64_t layout_hash = 0;
    Vec<FieldInfo> fields;
    // In order; none for a type that names no fields.
    Vec<Gap> gaps;
    Vec<std::byte> defaults;
    TypeId next_version = kNoType;
    // The registry revision of the last change to this entry that is not a new layout.
    uint64_t revision = 0;
    // Whether an observer hears of removals, so what a removed component held is kept for it.
    bool keeps_last = false;
};

struct FieldDesc {
    std::string name;
    uint32_t offset = 0, size = 0, count = 1;
    Scalar kind = Scalar::Bytes;
    Delivery delivery = Delivery::Pulled;
    bool operator==(const FieldDesc&) const = default;
};

struct TypeDesc {
    std::string name;
    uint32_t version = 1, size = 0, align = 1, flags = 0;
    Storage storage = Storage::Table;
    std::vector<FieldDesc> fields;
    std::string source;
    // Value of a default-constructed element, used for fields a reshape adds; empty means zeros.
    std::vector<std::byte> defaults;
    bool operator==(const TypeDesc&) const = default;
};

// A growing array is a heap block while small, then a reserved range (its size kept here, 0 in the heap).
struct Column {
    std::byte* data = nullptr;
    // A bit for each row written this step; those past the last row are clear.
    uint64_t* dirty = nullptr;
    uint32_t elem = 0;
    uint64_t reserved = 0;
};

// A give-back either finished its work or stopped where the step's budget ran out.
enum class Released : uint8_t { Done, Short };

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

// An entity's place in the tree, by slot: its parent, its index in the parent's child list, and its own child list.
struct Link {
    uint32_t parent = 0, idx = 0, kids = 0;
};

struct Table {
    TypeId* types = nullptr;
    Column* cols = nullptr;
    Id* ids = nullptr;
    Link* links = nullptr;
    uint64_t ids_reserved = 0, links_reserved = 0;
    uint32_t ntypes = 0, rows = 0, cap = 0;
    // The number of each block of rows there is room for.
    Vec<uint32_t> blocks;
    uint64_t key_hash = 0;
    HashIndex add_edges, remove_edges;
    Tail tail;
};

// Ids made one after another share a run of 1,024 local slots, a slot for each id. Free runs are used again lowest first.
constexpr uint32_t kRunBits = 10;
constexpr uint32_t kRunSlots = 1u << kRunBits;
constexpr uint32_t kRunMask = kRunSlots - 1;
constexpr uint32_t kPageBits = 12;
constexpr uint32_t kPageSlots = 1u << kPageBits;

// The id of a run's first slot and how many of its ids are alive. Run 0 is never used, so slot 0 means none.
struct IdRun {
    Id first;
    uint32_t live = 0;
};

// An entity as queries and child lists give it: its id.
struct Handle {
    Id id;
    constexpr Handle() = default;
    constexpr Handle(Id i) : id(i) {}
    constexpr operator Id() const { return id; }
};

// Where an entity's row is.
struct Loc {
    uint32_t table = 0, row = 0;
};

// A place says where an entity's row is, 0 when there is none: block of rows, sparse components (7 for that many or more), row in the block.
constexpr uint32_t kRowBits = 10;
constexpr uint32_t kBlockRows = 1u << kRowBits;
constexpr uint32_t kRowMask = kBlockRows - 1;
constexpr uint32_t kOneSparse = 1u << kRowBits;
constexpr uint32_t kSparseMask = 7 * kOneSparse;
constexpr uint32_t kBlockShift = kRowBits + 3;

// Blocks are numbered across the store: a block's table, the first of its rows and their links. No table has block 0.
struct RowBlock {
    uint32_t table = 0, row = 0;
    Link* links = nullptr;
};

DV_INLINE uint32_t place_at_row(const Table& t, uint32_t row) { return t.blocks[row >> kRowBits] << kBlockShift | (row & kRowMask); }

// Calls f(first, place, count) for each block that a table's first n rows stand in, with the place of its first row.
template <class F> DV_INLINE void each_block(const Table& t, uint32_t n, F&& f) {
    for (uint32_t first = 0; first < n; first += kBlockRows) f(first, place_at_row(t, first), std::min(n - first, kBlockRows));
}

// How many blocks of 1,024 members a pool has with room for n.
constexpr size_t pool_blocks(uint32_t n) { return (size_t(n) + kRowMask) >> kRowBits; }

// The place of each slot; pages never move, so a place's address holds for as long as its run has an entity.
struct PlacePage {
    uint32_t at[kPageSlots];
};

// Index + 1 of each slot's value in a pool, 0 when the slot's entity is not a member.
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
// Places take huge pages and go back a range at a time; sparse memberships keep small pages and go back singly.
using PlacePages = SlotPages<PlacePage, true, uint32_t(Arena::kHuge / sizeof(PlacePage))>;
using MemberPages = SlotPages<MemberPage, false, 1>;

// An id table entry: the ids of a run, their places and the run's number; no places mark an entry gone from a table being drained.
struct alignas(32) IdEntry {
    using Key = uint64_t;
    static constexpr bool kPlain = true;
    uint64_t key;
    uint32_t* places;
    uint32_t run;
    static bool empty(const IdEntry& e) { return !e.key; }
    static bool full(const IdEntry& e) { return e.places; }
    static uint64_t key_of(const IdEntry& e) { return e.key; }
    static constexpr uint64_t kGolden = 0x9E3779B97F4A7C15ull;
    static DV_INLINE uint64_t hash(uint64_t k) { return k * kGolden >> 32; }
    void make(uint64_t k, uint32_t* p, uint32_t r) {
        key = k;
        places = p;
        run = r;
    }
    static void transfer(IdEntry& to, const IdEntry& from) { to = from; }
    static void bury(IdEntry& e) { e.places = nullptr; }
    static void destroy(IdEntry& e) { e = {}; }
    static void shift(IdEntry& to, IdEntry& from) {
        to = from;
        from = {};
    }
};

// Id to run: SteadyCore over arena tables, whose dropped tables wait their idle steps and go back within a budget.
struct IdRuns : SteadyCore<IdEntry> {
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
    // What an id of no known run finds: run 0, whose places are all 0.
    Entry none{};

    // Makes the first table, before anything is looked up.
    void start(Arena* a, uint32_t* no_places);
    // The device stands lowest, so the runs of many devices spread over a small table too; never 0.
    static DV_INLINE uint64_t key(Id id) { return std::rotr(id.v, Id::kCounterBits) | uint64_t(kRunMask) << (64 - Id::kCounterBits); }
    // Nearly every key stands in its own bucket, so that one is looked at first.
    DV_INLINE const Entry& find(uint64_t key) const {
        const Entry& e = tab[Entry::hash(key) & (cap - 1)];
        return DV_LIKELY(e.key == key) ? e : search(key);
    }
    const Entry& insert(Arena* a, uint64_t key, uint32_t* places, uint32_t run);
    void erase(Arena* a, uint64_t key);
    // Gives back, oldest first, tables dropped `wait` steps before `now`, in huge pages within the budget.
    Released release_dropped(Arena* a, uint64_t now, uint64_t wait, size_t& budget);
    // On a step with no changes, moves a resize on, or starts a shrink, within the budget.
    Released settle(Arena* a, size_t& budget);

    // SteadyCore's tables from the arena: ranges for large ones, a waiting dropped table reused first.
    struct Tables {
        Arena* a;
        IdRuns& runs;
        Entry* make(uint64_t n);
        Entry* reuse(uint64_t n) { return runs.take_dropped(n); }
        void drop(Entry* t, uint64_t n);
    };

private:
    [[gnu::cold, gnu::noinline]] const Entry& search(uint64_t key) const;
    Entry* take_dropped(uint64_t cap);
};

// A sparse component's values; membership is found by the entity's slot, in pages made when first used.
struct Pool {
    TypeId type = kNoType;
    uint32_t elem = 0, count = 0, cap = 0;
    std::byte* data = nullptr;
    Id* owner = nullptr;
    uint64_t data_reserved = 0, owner_reserved = 0;
    // As a column's.
    uint64_t* dirty = nullptr;
    MemberPages member;
    Tail tail;
};

// Memory that went unused at `step`: a unit of place or membership pages, or the arrays of a table or pool.
struct Idle {
    enum Kind : uint32_t { Places, Members, TableTail, PoolTail };
    Kind kind;
    uint32_t owner, unit;
    uint64_t step;
};

// A child left without its parent when the parent was deleted.
struct Orphan {
    Id child, parent;
};

constexpr size_t bit_words(size_t n) { return (n + 63) / 64; }
DV_INLINE bool get_bit(const uint64_t* bits, uint32_t i) { return bits[i >> 6] >> (i & 63) & 1; }
DV_INLINE void set_bit(uint64_t* bits, uint32_t i) { bits[i >> 6] |= uint64_t(1) << (i & 63); }
DV_INLINE void clear_bit(uint64_t* bits, uint32_t i) { bits[i >> 6] &= ~(uint64_t(1) << (i & 63)); }

enum class Op : uint8_t { Create, Destroy, Add, Remove, Parent };

// Create/Destroy: type is the table, other the parent. Add/Remove: type is the component. Parent: other is the new parent.
struct StructOp {
    Op op;
    TypeId type;
    Id id;
    Id other;
};

// A component's type and its value, which stands outside the store.
struct ComponentValue {
    TypeId type = kNoType;
    const void* value = nullptr;
};

// What a component held when it was removed: which op in the log that was, and where its bytes are.
struct LastValue {
    size_t op;
    TypeId type;
    size_t at;
};

// The components of entities made alike, in the order given, and where the values of the next one go.
struct ComponentList {
    // A column of their table that takes a value, and which of the values given that is.
    struct Cell {
        Column* column;
        uint32_t value, size;
    };
    Vec<TypeId> types;
    Vec<Cell> cells;
    // Which of the components are sparse.
    Vec<uint32_t> sparse;
    uint32_t table = 1;
    // The block of rows where every one of these columns is marked, for the drain with this number.
    uint32_t marked_block = 0;
    uint64_t marked_for = 0;

    DV_INLINE bool of(std::span<const ComponentValue> values) const {
        if (types.n != values.size()) return false;
        for (size_t i = 0; i < types.n; ++i)
            if (types.data[i] != values[i].type) return false;
        return true;
    }
};

// A type's values in one block of rows and the marks of those rows; both null when the block's table has no such type.
struct TypeBlock {
    std::byte* values;
    uint64_t* dirty;
};

struct TypeMeta {
    uint32_t size;
    // Of a sparse type; the others have their values in tables, by block.
    int32_t pool;
    TypeBlock* blocks = nullptr;
    // A bit for each block of rows, or each 1,024 members of the pool, with a value written this step.
    uint64_t* changed = nullptr;
};

struct Store;

// An entity's children as handles, in no fixed order; kept past a change to the hierarchy, it ends instead of yielding.
struct Kids {
    const Store* s = nullptr;
    // The slots of the children.
    const uint32_t* list = nullptr;
    uint32_t n = 0;
    uint64_t version = 0;
    struct It {
        const Kids* k;
        uint32_t i;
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
    // Measured, from this machine's last step to this one.
    double step_seconds = 0;
    // Device numbers the node has handed out; never goes down.
    uint32_t next_device = 1;

    Vec<TypeInfo> types;
    Vec<TypeMeta> meta;
    // Whether each type has a value written this step; a byte each, as systems that write different types run at the same time.
    Vec<bool> changed_types;
    // How often the marks were taken and cleared.
    uint64_t drains = 0;
    HashIndex type_by_name;
    StableVec<Table> tables;
    HashIndex table_by_key;
    // Every list of components that an entity was made with, by number: 0 is none, 1 the one of no components.
    Vec<ComponentList> lists;
    HashIndex list_by_key;
    uint32_t last_list = 1;
    StableVec<Pool> pools;
    PlacePages pages;
    Vec<IdRun> runs;
    LowBits free_runs;
    IdRuns id_table;
    Vec<RowBlock> blocks;
    // How many blocks each type in a table has room for.
    uint32_t block_cap = 16;
    // The links of block 0, those of an entity that is not there.
    Link no_link;
    // Memory that went unused, in step order, waiting for give_back; at most one entry per unit, table or pool.
    Fifo<Idle> idle;
    // The next counter of each device; restoring and receiving only ever raise it.
    Vec<uint64_t> next_counters;
    int16_t* col_index = nullptr;
    uint32_t stride = 0, table_cap = 0;
    Vec<StructOp> log;
    // How many components the entities in it were made with; it reads as one op more for each.
    size_t adds_in_log = 0;
    // The last step whose log was longer than kLogKeep.
    uint64_t long_log_step = 0;
    Vec<LastValue> last_values;
    Vec<std::byte> last_bytes;
    // How many types keep last values.
    uint32_t keeping_last = 0;
    Vec<Orphan> orphans;
    Vec<Vec<uint32_t>> kid_lists;
    Vec<uint32_t> free_kid_lists;
    // Rises with every change to a child list or a slot's owner, so a kept Kids range can tell it is stale.
    uint64_t links_version = 0;
    std::byte tag_dummy[16] = {};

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
    // With values its one row goes straight into the table of all their types; the log reads as if each had been added.
    Id create(Id parent = {}, std::span<const ComponentValue> values = {});
    // The same for a list whose number is known, with a value for each of its components; their types aren't read.
    Id create(Id parent, uint32_t list, const ComponentValue* values);
    // The number of these components' list, looked up when it isn't the last one's; 0 if a type is unknown, dead or there twice.
    DV_INLINE uint32_t list_of(std::span<const ComponentValue> values) { return DV_LIKELY(lists.data[last_list].of(values)) ? last_list : find_list(values); }
    // After a type died, so that each list is checked again before it is used.
    void forget_lists();
    bool create_with_id(Id id, Id parent = {}, std::span<const ComponentValue> values = {});
    // Creates an element directly in a table (from table_for), components zeroed and marked changed.
    Id create_in(uint32_t table, Id parent = {});
    bool create_in_with_id(Id id, uint32_t table, Id parent = {});
    // Deletes one entity; its children stay, without a parent, and are listed in `orphans`.
    void destroy(Id id);
    template <class F> void drain_orphans(F&& f) {
        for (size_t i = 0; i < orphans.n; ++i) f(orphans.data[i]);
        orphans.clear();
    }
    void set_next_counter(uint16_t device, uint64_t next);
    uint64_t next_counter(uint16_t device) const { return device < next_counters.n ? next_counters[device] : 1; }

    // Where an id's place is kept, and its slot, the short number its parent, children and pools know it by; good while the entity lives.
    struct Seat {
        uint32_t* place;
        uint32_t slot;
    };
    static DV_INLINE Seat seat_in(const IdEntry& e, Id id) {
        const uint32_t low = uint32_t(id.v) & kRunMask;
        return {e.places + low, e.run << kRunBits | low};
    }
    // The place there is 0 when the entity is not alive.
    DV_INLINE Seat seat_of(Id id) const { return seat_in(id_table.find(IdRuns::key(id)), id); }
    // Seats of ids met one after another, where a run is looked up only when it changes; good until an entity is destroyed.
    struct Seats {
        const Store& s;
        // The run last met: its first id, none at first, and that id's seat.
        uint64_t first = ~uint64_t(0);
        Seat seat{};
        DV_INLINE Seat operator()(Id id) {
            if (DV_UNLIKELY((id.v ^ first) >= kRunSlots)) {
                first = id.v & ~uint64_t(kRunMask);
                seat = s.seat_of(Id(first));
            }
            const uint32_t low = uint32_t(id.v ^ first);
            return {seat.place + low, seat.slot + low};
        }
    };
    DV_INLINE uint32_t place_of(Id id) const { return *seat_of(id).place; }
    // The slot of a live entity, or 0.
    DV_INLINE uint32_t slot_of(Id id) const {
        const Seat seat = seat_of(id);
        return *seat.place ? seat.slot : 0;
    }
    DV_INLINE Id id_at(uint32_t s) const { return Id(runs.data[s >> kRunBits].first.v + (s & kRunMask)); }
    DV_INLINE uint32_t& place_at(uint32_t s) const { return pages.at.data[s >> kPageBits]->at[s & (kPageSlots - 1)]; }
    // Place 0 is in no table and has no parent or children.
    DV_INLINE Loc loc_of(uint32_t place) const {
        const RowBlock& b = blocks.data[place >> kBlockShift];
        return {b.table, b.row + (place & kRowMask)};
    }
    DV_INLINE Link& link_of(uint32_t place) const { return blocks.data[place >> kBlockShift].links[place & kRowMask]; }
    DV_INLINE Link& link_at(uint32_t s) const { return link_of(place_at(s)); }

    // Where a live entity's row is until the next structural change.
    DV_INLINE std::optional<Loc> loc(Id id) const {
        const uint32_t place = place_of(id);
        return place ? std::optional(loc_of(place)) : std::nullopt;
    }
    DV_INLINE bool alive(Id id) const { return place_of(id) != 0; }
    size_t live_entities() const {
        size_t n = 0;
        for (size_t t = 0; t < tables.n; ++t) n += tables[t].rows;
        return n;
    }
    // False when the entity has no sparse component; after seven at once it stays true.
    DV_INLINE bool may_have_sparse(Id id) const { return place_of(id) & kSparseMask; }
    Id parent(Id id) const { return parent(seat_of(id)); }
    Id parent(Seat seat) const {
        const uint32_t s = link_of(*seat.place).parent;
        return s ? id_at(s) : Id{};
    }

    // The value of a registered type in the row at a place, straight from the type's blocks; null when that table has no such type.
    DV_INLINE std::byte* placed(uint32_t place, TypeId t, uint32_t size) const {
        const TypeBlock* of_type = meta.data[t].blocks;
        std::byte* values = of_type ? of_type[place >> kBlockShift].values : nullptr;
        return values ? values + size_t(place & kRowMask) * size : nullptr;
    }
    DV_INLINE void* get(Id id, TypeId t) const { return get(seat_of(id), t); }
    DV_INLINE void* get(Seat seat, TypeId t) const { return t < meta.n ? get(seat, t, meta.data[t].size) : nullptr; }
    DV_INLINE void* get(Seat seat, TypeId t, uint32_t size) const {
        std::byte* v = placed(*seat.place, t, size);
        if (DV_LIKELY(v != nullptr)) return v;
        return *seat.place & kSparseMask ? get_sparse(seat.slot, t) : nullptr;
    }
    void* get_sparse(uint32_t s, TypeId t) const {
        if (meta.data[t].pool < 0) return nullptr;
        return pool_get_at(pools[size_t(meta.data[t].pool)], s);
    }
    bool has(Id id, TypeId t) const { return get(id, t) != nullptr; }

    void* add(Id id, TypeId t, const void* value) { return add(id, seat_of(id), t, value); }
    void* add(Id id, Seat seat, TypeId t, const void* value);
    void remove(Id id, TypeId t) { remove(id, seat_of(id), t); }
    void remove(Id id, Seat seat, TypeId t);

    // A type's values and marks in a block of rows, or in 1,024 members of its pool.
    TypeBlock values_in(TypeId t, uint32_t block) const {
        const TypeMeta& m = meta.data[t];
        if (m.pool < 0) return m.blocks[block];
        const Pool& p = pools[size_t(m.pool)];
        return {pool_at(p, block << kRowBits), p.dirty + (size_t(block) << kRowBits) / 64};
    }

    // Every write marks three things: the value, its block and its type.
    void mark(Id id, TypeId t);
    DV_INLINE void mark_placed(uint32_t place, TypeId t) { mark_row(place >> kBlockShift, place & kRowMask, t); }
    // By block and row, for loops over the rows of a block.
    DV_INLINE void mark_row(uint32_t block, uint32_t row, TypeId t) {
        set_bit(meta.data[t].blocks[block].dirty, row);
        mark_block(block, t);
    }
    DV_INLINE void mark_member(Pool& p, uint32_t i) {
        set_bit(p.dirty, i);
        mark_block(i >> kRowBits, p.type);
    }
    // A marked block's type is marked already, also if the process dies in between, so only a block's first write in a step sets anything.
    DV_INLINE void mark_block(uint32_t block, TypeId t) {
        uint64_t* changed = meta.data[t].changed;
        if (get_bit(changed, block)) return;
        changed_types.data[t] = true;
        set_bit(changed, block);
    }
    // Marks a type's values in the first n rows of a table.
    void mark_rows(const Table& tb, TypeId t, uint32_t n);

    bool set_parent(Id id, Id parent);
    Kids kids(Id id) const { return kids(seat_of(id)); }
    Kids kids(Seat seat) const {
        const Vec<uint32_t>& v = kid_lists.data[link_of(*seat.place).kids];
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

    // Calls f(id, type, value) for every value written since the last drain, type by type, and clears the marks; f writes nothing.
    template <class F> void drain_changes(F&& f);
    // The same for one type.
    template <class F> void drain_changes_of(TypeId t, F&& f);
    template <class F> void drain_log(F&& f) {
        for (size_t i = 0; i < log.n; ++i) {
            const StructOp op = log.data[i];
            if (op.op != kMadeWith) {
                f(op);
                continue;
            }
            f(StructOp{Op::Create, 1, op.id, op.other});
            for (TypeId t : lists[op.type].types) f(StructOp{Op::Add, t, op.id, {}});
        }
        empty(log);
        adds_in_log = 0;
        empty(last_values);
        empty(last_bytes);
    }
    // A log with room for more goes back once none was as long for kIdleSteps; freed every step, its pages would be faulted in every step.
    static constexpr size_t kLogKeep = 1 << 16;
    template <class T> void empty(Vec<T>& v) {
        if (v.n > kLogKeep) long_log_step = step;
        if (v.cap > kLogKeep && long_log_step + kIdleSteps <= step) v.free(arena);
        else v.clear();
    }
    void keep_last(TypeId t, bool on);

    // The index of a slot's value in a pool, or -1; the slot of an entity that is gone has none.
    DV_INLINE int32_t pool_index_at(const Pool& p, uint32_t s) const {
        const MemberPage* m = p.member.get(s >> kPageBits);
        return m ? int32_t(m->at[s & (kPageSlots - 1)]) - 1 : -1;
    }
    DV_INLINE int32_t pool_index(const Pool& p, Id id) const { return pool_index_at(p, seat_of(id).slot); }
    DV_INLINE std::byte* pool_at(const Pool& p, uint32_t i) const {
        return p.elem ? p.data + size_t(i) * p.elem : const_cast<std::byte*>(tag_dummy);
    }
    DV_INLINE void* pool_get_at(const Pool& p, uint32_t s) const {
        int32_t i = pool_index_at(p, s);
        return i < 0 ? nullptr : pool_at(p, uint32_t(i));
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

    // The seat for an id that is not alive, in its run or in the lowest free one.
    Seat take_seat(Id id);
    void free_seat(Id id, Seat seat);
    // Arrays past this size grow in a reserved range instead of being copied.
    static constexpr size_t kHeapArray = size_t(256) << 10;
    void* grow_array(void* p, uint64_t& reserved, size_t used, size_t need, size_t align);
    void ensure_stride(uint32_t ntypes);
    void ensure_table_cap(uint32_t n);
    void ensure_block_cap(uint32_t n);
    // Where the values, marks and links of a table's blocks are, after its arrays moved or got room.
    void refresh_bases(uint32_t table);
    void table_reserve(Table& t, uint32_t rows);
    // The place of a new row.
    uint32_t table_push(uint32_t table, Id id, Link link);
    void table_remove_row(uint32_t table, uint32_t row);
    void move_row(Id id, Seat seat, uint32_t to);
    void pool_set_index(Pool& p, uint32_t s, uint32_t i);
    std::byte* pool_append(Pool& p, Id id, uint32_t s);
    void pool_remove(Pool& p, uint32_t s, uint32_t i);
    void attach(uint32_t s, Link& link, uint32_t parent, Link& parent_link);
    void detach(Link& link);
    void push_log(Op op, Id id, TypeId t = kNoType, Id other = {});
    // Before a component goes, for the op logged next.
    void note_last(TypeId t, const void* value);

private:
    // Only in the log, one entry for an entity made with a list of components: type is the list, other the parent.
    static constexpr Op kMadeWith = Op(uint8_t(Op::Parent) + 1);

    uint32_t find_list(std::span<const ComponentValue> values);
    // Takes an id made elsewhere; false when it is alive.
    bool claim(Id id);
    // Puts an entity in a table under an id nothing holds: one just made, or one claimed.
    void place(Id id, uint32_t table, Id parent);
    void place(Id id, Id parent, std::span<const ComponentValue> values);
    void place(Id id, Id parent, uint32_t list, const ComponentValue* values);
    // Its row there, whose values are still to be written, and its entry in the log.
    Seat place_row(Id id, uint32_t table, Id parent, Op op, TypeId type);
    // Its value in a pool that it isn't in yet.
    std::byte* join(Pool& p, Id id, Seat seat, const void* value);
    // Room for the blocks from one count to another, those of tables without the type.
    void add_blocks(TypeMeta& m, uint32_t from, uint32_t to);
    const IdEntry& start_run(Id id);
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
inline Handle Kids::It::operator*() const {
    return k->current() ? Handle(k->s->id_at(k->list[i])) : Handle();
}

namespace detail {
// Clears the words of the first n bits and calls f(i) for each bit that was set; which words have any is found without a branch, 64 at a time.
template <class F> DV_INLINE void take_bits(uint64_t* bits, size_t n, F&& f) {
    const size_t words = bit_words(n);
    for (size_t first = 0; first < words; first += 64) {
        uint64_t some = 0;
        for (size_t w = first, end = std::min(first + 64, words); w < end; ++w) some |= uint64_t(bits[w] != 0) << (w - first);
        for (; some; some &= some - 1) {
            const size_t w = first + size_t(std::countr_zero(some));
            uint64_t word = bits[w];
            bits[w] = 0;
            for (; word; word &= word - 1) f(uint32_t(w * 64) + uint32_t(std::countr_zero(word)));
        }
    }
}

// Calls f(i) for each i whose flag is set, looking at eight at a time.
template <class F> DV_INLINE void each_set(const Vec<bool>& flags, F&& f) {
    for (size_t first = 0; first < flags.n; first += 8) {
        uint64_t some;
        std::memcpy(&some, flags.data + first, sizeof(some));
        for (; some; some &= some - 1) f(uint32_t(first) + uint32_t(std::countr_zero(some)) / 8);
    }
}

// How many of n rows stand in the block whose first row is this one.
DV_INLINE uint32_t rows_in_block(uint32_t n, uint32_t first) { return n > first ? std::min(n - first, kBlockRows) : 0; }
} // namespace detail

template <class F> void Store::drain_changes(F&& f) {
    detail::each_set(changed_types, [&](TypeId t) { drain_changes_of(t, f); });
}

template <class F> void Store::drain_changes_of(TypeId t, F&& f) {
    ++drains;
    const TypeMeta m = meta[t];
    changed_types.data[t] = false;
    if (m.pool >= 0) {
        const Pool& p = pools[size_t(m.pool)];
        detail::take_bits(m.changed, pool_blocks(p.cap), [&](uint32_t block) {
            const uint32_t first = block << kRowBits;
            detail::take_bits(p.dirty + first / 64, detail::rows_in_block(p.count, first), [&](uint32_t i) {
                f(p.owner[first + i], t, p.elem ? p.data + size_t(first + i) * p.elem : nullptr);
            });
        });
        return;
    }
    detail::take_bits(m.changed, blocks.n, [&](uint32_t block) {
        const uint32_t first = blocks[block].row;
        const Table& tb = tables[blocks[block].table];
        const Id* ids = tb.ids + first;
        const std::byte* values = m.blocks[block].values;
        detail::take_bits(m.blocks[block].dirty, detail::rows_in_block(tb.rows, first), [&](uint32_t row) { f(ids[row], t, m.size ? values + size_t(row) * m.size : nullptr); });
    });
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
