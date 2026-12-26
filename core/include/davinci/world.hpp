#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <tuple>
#include <utility>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/kept.hpp"
#include "davinci/store.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace dv {

// Storage and flags a component type registers with unless code registers it explicitly first.
template <class T> struct ComponentTraits {
    static constexpr Storage storage = Storage::Table;
    static constexpr uint32_t flags = 0;
};

#define DV_SPARSE(T)                                               \
    namespace dv {                                                 \
    template <> struct ComponentTraits<T> {                        \
        static constexpr Storage storage = Storage::Sparse;        \
        static constexpr uint32_t flags = 0;                       \
    };                                                             \
    }

// Device-local types, such as events: never synced or saved, so every device binds them on its own.
#define DV_LOCAL(T)                                                \
    namespace dv {                                                 \
    template <> struct ComponentTraits<T> {                        \
        static constexpr Storage storage = Storage::Sparse;        \
        static constexpr uint32_t flags = kTypeNoSync | kTypeNoSave; \
    };                                                             \
    }

// Device-local types kept with the world on disk, such as what a device's saved world holds of its own writes.
#define DV_SPARSE_LOCAL_SAVED(T)                                       namespace dv {                                                     template <> struct ComponentTraits<T> {                                static constexpr Storage storage = Storage::Sparse;                static constexpr uint32_t flags = kTypeNoSync;                 };                                                                 }

// Write access that marks the component changed when it is written through; in agents' code it keeps the old value instead.
template <class T> class Mut {
public:
    // The value in a row of a block, or at an index in a pool.
    Mut(T* p, Store* s, Kept* kept, TypeId type, uint32_t block, uint32_t row)
        : p_(p), dirty_(s->meta.data[type].blocks[block].dirty), store_(s), kept_(kept), type_(type), at_(row), block_(block) {}
    Mut(T* p, Store* s, Kept* kept, const Pool& pool, uint32_t index)
        : p_(p), dirty_(pool.dirty), store_(s), kept_(kept), type_(pool.type), at_(index), block_(index >> kRowBits) {}
    T* operator->() const {
        touch();
        return p_;
    }
    T& operator*() const {
        touch();
        return *p_;
    }
    const T& get() const { return *p_; }

private:
    void touch() const {
        if (DV_UNLIKELY(kept_ != nullptr)) {
            kept_->row(type_, block_, at_ & kRowMask);
            if constexpr (kWay != Way::AtCollect) return;
        }
        set_bit(dirty_, at_);
        store_->mark_block(block_, type_);
    }
    T* p_;
    uint64_t* dirty_;
    Store* store_;
    Kept* kept_;
    TypeId type_;
    uint32_t at_, block_;
};

namespace detail {
// A tag has no bytes in the store: every entity's is the same place.
template <class T> constexpr bool is_tag() {
    if constexpr (HasReflect<T>::value) return Reflect<T>::tag;
    else return std::is_empty_v<T>;
}
template <class T> inline constexpr uint32_t kStoredSize = is_tag<T>() ? 0 : uint32_t(sizeof(T));
// Whether a loop over T, as a query names it, may write a value.
template <class T> inline constexpr bool kWrites = !std::is_const_v<T> && !is_tag<std::remove_const_t<T>>();

// Runs f when a loop ends, also when code in it throws.
template <class F> struct AtEnd {
    F f;
    explicit AtEnd(F run) : f(std::move(run)) {}
    DV_INLINE ~AtEnd() { f(); }
};

// One component's column in a table, its address read once so that a loop over the rows can be inlined and vectorised.
template <class T> struct TableColumn {
    static constexpr bool kTag = is_tag<std::remove_const_t<T>>();

    TableColumn(Store& s, Kept* kept, const Table& t, uint32_t column)
        : values(reinterpret_cast<T*>(t.cols[column].elem ? t.cols[column].data : s.tag_dummy)), store(&s), kept(kept), table(&t), type(t.types[column]) {}

    DV_INLINE T& at(uint32_t row) const { return values[kTag ? 0 : row]; }
    // A value as each_tracked hands it out, in a row of a block and that block's first row in the table.
    DV_INLINE decltype(auto) tracked(uint32_t first, uint32_t block, uint32_t row) const {
        if constexpr (std::is_const_v<T>) return at(first + row);
        else return Mut<T>(&at(first + row), store, kept, type, block, row);
    }
    // Keeps n rows from the first of a block on, before agents' code is handed them; true when the loop may settle that block.
    bool keep(uint32_t first, uint32_t n) const {
        if constexpr (kWrites<T>) return kept->rows(type, place_at_row(*table, first) >> kBlockShift, n);
        else return false;
    }
    void settle(uint32_t first) const { kept->settle(type, place_at_row(*table, first) >> kBlockShift); }
    void mark(uint32_t rows) const {
        if constexpr (kWrites<T>) store->mark_rows(*table, type, rows);
    }

    T* values;
    Store* store;
    Kept* kept;
    const Table* table;
    TypeId type;
};
} // namespace detail

class World;
class Payloads;

// A C++ type this world cannot bind gets a placeholder number of its own; reads find nothing and writes are reported.
constexpr TypeId kUnboundBase = 0xF0000000u;
DV_INLINE bool unbound(TypeId t) { return t >= kUnboundBase && t != kNoType; }

// Raised for each child of a deleted element, on every device that applies the delete.
struct ParentGone {
    Id parent;
};

struct Change {
    Id id;
    TypeId type;
    Author author;
};

struct LoggedOp {
    StructOp op;
    Author author;
};

// A change to the store's structure a deferred world queued instead of making, for the process that owns the store; an event, for it to emit.
struct StructChange {
    enum class Kind : uint8_t { Create, Destroy, Set, Remove, Parent, Copy, Register, Event };
    Kind kind = Kind::Create;
    // The element; Create, Copy: the id reserved for the new one.
    Id id;
    // Create, Parent, Copy.
    Id parent;
    // Copy: the element copied.
    Id source;
    // Set, Remove, Event; Register: the placeholder the deferred world uses until it rebinds.
    TypeId type = kNoType;
    // Set: false adds with defaults; Event: the event's bytes are in value.
    bool has_value = false;
    std::vector<std::byte> value;
    TypeDesc desc;
};

namespace detail {
// How many C++ component types a process can number, so that a world finds each in one step.
constexpr uint32_t kMaxTypeKeys = 1u << 16;
uint32_t next_type_key();
template <class T> uint32_t type_key() {
    static const uint32_t key = next_type_key();
    return key;
}
} // namespace detail

class QueryBase {
public:
    size_t count();

protected:
    QueryBase(World* w, std::vector<TypeId> table_req, std::vector<TypeId> sparse_req);
    void refresh();
    bool matches(uint32_t table) const;

    World* w_;
    std::vector<TypeId> table_req_, sparse_req_, table_excl_, sparse_excl_;
    std::vector<uint32_t> matched_;
    size_t seen_ = 0;
    friend class World;
};

template <class... Ts> class Query : public QueryBase {
public:
    static constexpr size_t N = sizeof...(Ts);

    template <class X> Query& without();

    // f(Id, Ts&...). Non-const components are marked changed for every element visited.
    template <class F> void each(F&& f);
    // f(Id, Mut<T> or const T&...). Only components written through Mut are marked changed.
    template <class F> void each_tracked(F&& f);
    // f(n, ids, T*...) once per run of rows, for bulk operations over whole columns; non-const columns are marked changed.
    template <class F> void each_chunk(F&& f);

private:
    friend class World;
    Query(World* w, std::vector<TypeId> table_req, std::vector<TypeId> sparse_req, std::array<TypeId, N> ids, std::array<bool, N> sparse)
        : QueryBase(w, std::move(table_req), std::move(sparse_req)), ids_(ids), sparse_(sparse) {}
    bool tables_only() const { return sparse_req_.empty() && sparse_excl_.empty(); }
    // f(table, rows, detail::TableColumn<Ts>...) for each matching table that has rows.
    template <class F> void each_table(F&& f);
    template <bool Tracked, class F> void run_sparse(F&& f);
    std::array<TypeId, N> ids_;
    std::array<bool, N> sparse_;
};

class World {
public:
    // Address only, committed as written; the iPad asks for less, since iOS maps about 63 GB without the entitlement.
#if defined(__APPLE__) && TARGET_OS_IPHONE
    static constexpr size_t kDefaultReserve = size_t(8) << 30;
#else
    static constexpr size_t kDefaultReserve = size_t(1) << 40;
#endif

    // A world with its own private arena; reports at start when the system gave it less address than asked.
    static std::unique_ptr<World> create(uint16_t device, size_t reserve = kDefaultReserve);
    // A world over an existing store (the node's shared worlds).
    explicit World(Store* s);
    ~World();
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    Store& store() { return *s_; }
    const Store& store() const { return *s_; }
    // Heavy data by content hash, one store per world.
    Payloads& payloads();
    uint16_t device() const { return s_->device; }
    uint64_t step_number() const { return s_->step; }
    // The board's step: the node's own count; on an iPad, the latest node step it applied.
    uint64_t board_step() const { return follows_registry_ ? board_step_ : s_->step; }
    void set_board_step(uint64_t step) { board_step_ = step; }
    // The last step whose changes are safely on disk; with nothing saving the world, every step counts.
    uint64_t durable_step() const { return durable_.load(std::memory_order_acquire); }
    // Called by whatever saves the world, from any thread.
    void set_durable_step(uint64_t step) { durable_.store(step, std::memory_order_release); }
    // Something that cannot go on until this step is on disk asks for it; whatever saves the world syncs at this step's end.
    void need_durable() { durable_needed_ = true; }
    bool take_durable_need() { return std::exchange(durable_needed_, false); }
    // The last step a machine's session file covers, set by its sync from any thread; ~0 when no session file holds the save back.
    void set_session_step(uint64_t step);
    // Whatever saves the world waits here before writing a step, so a crash never leaves a saved change its session file lacks.
    void wait_session_step(uint64_t step);
    // How payloads of a type's field reach iPads; only the registry's owner, the node, changes it.
    void set_delivery(TypeId t, std::string_view field, Delivery d);

    template <class T> TypeId type();
    template <class T> TypeId component(Storage storage, uint32_t flags = 0);
    TypeId component(const TypeDesc& d);
    // An iPad's world takes every type from the board's registry instead of registering its own.
    void follow_registry(bool on) { follows_registry_ = on; }
    bool follows_registry() const { return follows_registry_; }
    // Forgets cached type numbers, after the registry is replaced.
    void reset_types() { std::fill(type_cache_.begin(), type_cache_.end(), kNoType); }
    // Types this world could not bind are looked up again after the registry grows; their observers move with them.
    void rebind_types();
    // Converts the values of an older layout to a newer one by field name; false if any cannot convert.
    bool convert_values(TypeId from, TypeId to);

    Id create(Id parent = {});
    // As create(), with an id reserved elsewhere; false if the id is taken.
    bool create_with_id(Id id, Id parent = {});

    // Deferred, as agent code's world is: reads and value writes in place, structural changes queued for the owner.
    void set_deferred(bool on);
    bool deferred() const { return deferred_; }
    // Agents' code's copies of what it was handed to write; none in the process that owns the store.
    Kept* kept() { return keeping_; }
    // At a turn's end: marks the values agents' code left different.
    void settle() { kept_.settle_all(); }
    // The queued changes, leaving none, at a turn's end.
    std::vector<StructChange> take_structure();
    bool destroy(Handle h);
    bool alive(Handle h) const { return s_->alive(h); }
    template <class T> bool set(Handle h, const T& v) { return set_raw(h, type<T>(), &v); }
    template <class T> bool add(Handle h) { return set_raw(h, type<T>(), nullptr); }
    template <class T> bool remove(Handle h) { return remove_raw(h, type<T>()); }
    template <class T> bool has(Handle h) { return s_->has(h, type<T>()); }
    template <class T> const T* get(Handle h) {
        const TypeId t = type<T>();
        return t < s_->meta.n ? static_cast<const T*>(s_->get(s_->seat_of(h), t, detail::kStoredSize<T>)) : nullptr;
    }
    template <class T> std::optional<T> read(Handle h) {
        const T* p = get<T>(h);
        return p ? std::optional<T>(*p) : std::nullopt;
    }
    template <class T> Mut<T> write(Handle h);
    bool set_raw(Handle h, TypeId t, const void* value);
    bool remove_raw(Handle h, TypeId t);
    void touch(Handle h, TypeId t);
    bool set_parent(Handle h, Handle parent);
    // An event for the element, heard in this world; a deferred world queues it for the process that owns the store. E is a board type.
    template <class E> bool send(Handle target, const E& e) { return send_raw(target, type<E>(), &e, sizeof(E)); }
    bool send_raw(Handle target, TypeId t, const void* data, size_t size);

    Id parent(Handle h) const { return s_->parent(h); }
    Kids kids(Handle h) const { return s_->kids(h); }
    template <class F> void children(Handle h, F&& f) const { s_->children(h, std::forward<F>(f)); }
    Id copy(Id id);
    Id copy(Id id, Id parent);
    // The copy's root takes `root`, reserved elsewhere; its descendants get fresh ids. None if `root` is taken.
    Id copy_as(Id source, Id parent, Id root);

    template <class... Ts> Query<Ts...> query();

    using SystemFn = std::function<void(World&)>;
    void system(std::string name, SystemFn fn, Author author = {});
    void system_before(const std::string& before, std::string name, SystemFn fn, Author author = {});
    // After the named system, or first when no system has that name.
    void system_after(const std::string& after, std::string name, SystemFn fn, Author author = {});
    void replace_system(const std::string& name, SystemFn fn);
    void enable_system(const std::string& name, bool on);
    bool has_system(const std::string& name) const;
    // Runs a named system now, as its author.
    void run_system(const std::string& name);

    using ObserverFn = std::function<void(World&, Id, const void*)>;
    // f(World&, Id, const E&) for each event of type E emitted this step.
    template <class E, class F> void on(F&& fn, Author author = {}) {
        on_event_[type<E>()].push_back({[fn = std::forward<F>(fn)](World& w, Id id, const void* d) { fn(w, id, *static_cast<const E*>(d)); }, author, {}});
    }
    // A named observer, which code can remove (and so replace) by name.
    template <class E, class F> void on(const std::string& name, F&& fn, Author author = {}) {
        on_event_[type<E>()].push_back({[fn = std::forward<F>(fn)](World& w, Id id, const void* d) { fn(w, id, *static_cast<const E*>(d)); }, author, name});
    }
    // A named observer of events of type t, for code that knows the type only by its number (the board's agent code).
    void on_raw(TypeId t, std::string name, ObserverFn fn, Author author = {}) { on_event_[t].push_back({std::move(fn), author, std::move(name)}); }
    void remove_observer(const std::string& name);
    bool has_observer(const std::string& name) const;
    template <class E> void emit(Id id, const E& e) { emit_raw(type<E>(), id, &e, sizeof(E)); }
    // f(World&, Id) when an element gains or loses T; f(World&, Id, const T&) when T changes.
    template <class T, class F> void on_add(F&& fn, Author author = {}) {
        on_add_[type<T>()].push_back({[fn = std::forward<F>(fn)](World& w, Id id, const void*) { fn(w, id); }, author, {}});
    }
    template <class T, class F> void on_add(const std::string& name, F&& fn, Author author = {}) {
        on_add_[type<T>()].push_back({[fn = std::forward<F>(fn)](World& w, Id id, const void*) { fn(w, id); }, author, name});
    }
    template <class T, class F> void on_remove(F&& fn, Author author = {}) {
        on_remove_[type<T>()].push_back({[fn = std::forward<F>(fn)](World& w, Id id, const void*) { fn(w, id); }, author, {}});
    }
    template <class T, class F> void on_set(F&& fn, Author author = {}) {
        on_set_[type<T>()].push_back({[fn = std::forward<F>(fn)](World& w, Id id, const void* d) { fn(w, id, *static_cast<const T*>(d)); }, author, {}});
    }
    // An event is tagged with the board step it was sent at: now for one emitted here, else its sender's.
    void emit_raw(TypeId t, Id id, const void* data, size_t size) { emit_raw(t, id, data, size, board_step()); }
    void emit_raw(TypeId t, Id id, const void* data, size_t size, uint64_t step);
    // The step the event an observer hears is tagged with, as Croquet's now() is; elsewhere the board step.
    uint64_t event_step() const { return event_step_ == kNoEventStep ? board_step() : event_step_; }
    static constexpr uint64_t kNoEventStep = ~uint64_t(0);
    // What event_step() names while code outside dispatch delivers one event (the board process); kNoEventStep clears it.
    void set_event_step(uint64_t step) { event_step_ = step; }

    using PublishFn = std::function<void(World&, std::span<const Change>, std::span<const LoggedOp>)>;
    using HookFn = std::function<void(World&)>;
    // Hooks return an id; whoever registered one removes it before it goes away.
    uint64_t on_publish(PublishFn fn) {
        publish_.push_back({++next_hook_, std::move(fn)});
        return next_hook_;
    }
    uint64_t on_step_begin(HookFn fn) {
        step_begin_.push_back({++next_hook_, std::move(fn)});
        return next_hook_;
    }
    // Runs once per observer round, before its changes are collected, so what it emits is heard next round.
    uint64_t on_observer_round(HookFn fn) {
        observer_round_.push_back({++next_hook_, std::move(fn)});
        return next_hook_;
    }
    void remove_hook(uint64_t id);
    void remove_system(const std::string& name);

    // Order inside a step: incoming changes (step-begin hooks), systems in registered order, observers, publish.
    void step();
    void dispatch() { dispatch_observers(); }
    void collect(Author author);
    // This step's changes and structural ops so far, pending ones collected first.
    std::span<const Change> step_changes();
    std::span<const LoggedOp> step_ops();
    void flush() {
        if (!cmds_.empty() && !iterating_) apply_commands();
    }
    bool iterating() const { return iterating_ > 0; }
    Author author() const { return author_; }
    void set_author(Author a) { author_ = a; }
    // Problems that are not fatal, such as a type this world cannot bind; the default prints them.
    std::function<void(const std::string&)> on_error;
    void report(const char* fmt, ...);

private:
    template <class... Ts> friend class Query;
    friend class QueryBase;

    struct System {
        std::string name;
        SystemFn fn;
        Author author;
        bool enabled = true;
    };
    struct Observer {
        ObserverFn fn;
        Author author;
        std::string name;
    };
    enum class CmdKind : uint8_t { Create, Destroy, Set, Remove, Parent, Copy, Reshape };
    struct Cmd {
        CmdKind kind;
        TypeId type;
        Id id, other, extra;
        uint32_t off, size;
        bool has_value;
    };
    // Events pack as header + 8-aligned payload; handlers emit into events_ while events_work_ is read.
    struct EventHdr {
        TypeId type;
        uint32_t size;
        Id id;
        uint64_t step;
    };

    TypeId resolve(uint32_t key, TypeDesc (*describe_fn)());
    void remember(uint32_t key, TypeDesc (*describe_fn)(), TypeId t);
    TypeId placeholder(uint32_t key) const { return kUnboundBase + key; }
    bool dead(TypeId t) const { return t < s_->types.n && (s_->types[t].flags & kTypeDead); }
    // The board's type for this layout, else a placeholder whose registration is queued.
    TypeId bound_or_queued(const TypeDesc& d, uint32_t key);
    TypeId queue_type(const TypeDesc& d, uint32_t key);
    const TypeDesc* queued_type(TypeId t) const;
    // A value's size for a type this world can write: bound, or queued by this deferred world.
    bool sized(TypeId t, uint32_t& size) const;
    StructChange& queue(StructChange::Kind kind, Id id, Id parent = {}, TypeId type = kNoType);
    void create_later(Id id, Id parent);
    Id copy_later(Id source, Id parent, Id root);
    void move_observers(TypeId from, TypeId to);
    bool reshape(TypeId from, TypeId to, const std::vector<std::byte>& defaults);
    void apply_commands();
    void dispatch_observers();
    void run_observers(std::unordered_map<TypeId, std::deque<Observer>>& map, TypeId t, Id id, const void* data);
    void run_list(std::deque<Observer>& list, Id id, const void* data);

    Store* s_;
    Kept kept_{s_};
    Kept* keeping_ = nullptr;
    Arena* owned_arena_ = nullptr;
    std::unique_ptr<Payloads> payloads_;
    TypeId t_parent_gone_ = kNoType;
    // By a C++ type's number, its type here, kNoType until first met; never resized.
    std::vector<TypeId> type_cache_ = std::vector<TypeId>(detail::kMaxTypeKeys, kNoType);
    std::vector<TypeDesc (*)()> describers_;
    uint64_t board_step_ = 0;
    std::atomic<uint64_t> durable_{~uint64_t(0)};
    bool durable_needed_ = false;
    std::mutex session_m_;
    std::condition_variable session_cv_;
    uint64_t session_step_ = ~uint64_t(0);
    std::vector<std::shared_ptr<System>> systems_;
    std::unordered_map<TypeId, std::deque<Observer>> on_event_, on_add_, on_remove_, on_set_;
    std::vector<Cmd> cmds_;
    std::vector<std::byte> cmd_data_;
    bool deferred_ = false;
    std::vector<StructChange> structure_;
    // Each queued type's placeholder and its Register in structure_.
    std::vector<std::pair<TypeId, size_t>> queued_types_;
    std::vector<std::vector<std::byte>> reshape_defaults_;
    std::vector<std::byte> events_, events_work_;
    uint64_t event_step_ = kNoEventStep;
    std::vector<Change> changes_, published_changes_;
    std::vector<LoggedOp> ops_, published_ops_;
    size_t seen_changes_ = 0, seen_ops_ = 0;
    std::vector<std::pair<uint64_t, PublishFn>> publish_;
    std::vector<std::pair<uint64_t, HookFn>> step_begin_, observer_round_;
    uint64_t next_hook_ = 0;
    int iterating_ = 0;
    bool follows_registry_ = false;
    Author author_;
};

template <class T> TypeDesc describe_default() {
    return describe<T>({}, ComponentTraits<T>::storage);
}

template <class T> TypeDesc describe_registered() {
    TypeDesc d = describe_default<T>();
    d.flags |= ComponentTraits<T>::flags;
    return d;
}

template <class T> TypeId World::type() {
    const uint32_t key = detail::type_key<T>();
    const TypeId t = type_cache_[key];
    return DV_LIKELY(t != kNoType) ? t : resolve(key, &describe_registered<T>);
}

template <class T> TypeId World::component(Storage storage, uint32_t flags) {
    TypeDesc d = describe<T>({}, storage);
    d.flags |= flags;
    uint32_t key = detail::type_key<T>();
    remember(key, &describe_registered<T>, deferred_ ? bound_or_queued(d, key) : component(d));
    return type_cache_[key];
}

// One lookup: the entity's seat finds its row and its pool entry.
template <class T> Mut<T> World::write(Handle h) {
    const TypeId t = type<T>();
    DV_CHECK(t < s_->meta.n, "write: entity has no unbound type");
    const Store::Seat seat = s_->seat_of(h);
    const uint32_t place = *seat.place;
    if (std::byte* v = s_->placed(place, t, detail::kStoredSize<T>)) return Mut<T>(reinterpret_cast<T*>(v), s_, kept(), t, place >> kBlockShift, place & kRowMask);
    Pool* p = s_->meta[t].pool >= 0 ? &s_->pools[size_t(s_->meta[t].pool)] : nullptr;
    const int32_t at = p ? s_->pool_index_at(*p, seat.slot) : -1;
    DV_CHECK(at >= 0, "write: entity has no %s", s_->type(t).name.p);
    return Mut<T>(reinterpret_cast<T*>(s_->pool_at(*p, uint32_t(at))), s_, kept(), *p, uint32_t(at));
}

template <class... Ts> Query<Ts...> World::query() {
    std::array<TypeId, sizeof...(Ts)> ids{type<std::remove_const_t<Ts>>()...};
    std::array<bool, sizeof...(Ts)> sparse{};
    std::vector<TypeId> table_req, sparse_req;
    for (size_t i = 0; i < ids.size(); ++i) {
        sparse[i] = ids[i] < s_->meta.n && s_->meta[ids[i]].pool >= 0;
        (sparse[i] ? sparse_req : table_req).push_back(ids[i]);
    }
    return Query<Ts...>(this, std::move(table_req), std::move(sparse_req), ids, sparse);
}

template <class... Ts> template <class X> Query<Ts...>& Query<Ts...>::without() {
    TypeId t = w_->type<X>();
    (t < w_->s_->meta.n && w_->s_->meta[t].pool >= 0 ? sparse_excl_ : table_excl_).push_back(t);
    matched_.clear();
    seen_ = 0;
    return *this;
}

// Finds each table's columns once, before its first row, so the loops below look nothing up.
template <class... Ts> template <class F> void Query<Ts...>::each_table(F&& f) {
    refresh();
    Store& s = *w_->s_;
    // Structural changes made inside f are applied when the outermost iteration ends, even if f throws.
    struct Iterating {
        World* w;
        explicit Iterating(World* w) : w(w) { ++w->iterating_; }
        ~Iterating() {
            if (--w->iterating_ == 0) w->flush();
        }
    } guard(w_);
    for (uint32_t ti : matched_) {
        Table& tb = s.tables[ti];
        if (!tb.rows) continue;
        const int16_t* at = s.col_index + size_t(ti) * s.stride;
        [&]<size_t... I>(std::index_sequence<I...>) {
            f(tb, tb.rows, detail::TableColumn<Ts>(s, w_->kept(), tb, uint32_t(at[ids_[I]]))...);
        }(std::index_sequence_for<Ts...>{});
    }
}

template <class... Ts> template <class F> void Query<Ts...>::each(F&& f) {
    if (!tables_only()) return run_sparse<false>(f);
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        const Kept* const kept = w_->kept();
        uint32_t reached = 0;
        const detail::AtEnd marks([&] {
            if (marks_visited(kept)) (cols.mark(reached), ...);
        });
        // Agents' code is handed a block at a time, each kept first; the process that owns the store runs over the table at once.
        while (reached < rows) {
            const uint32_t first = reached, end = kept ? std::min(rows, first + kBlockRows) : rows;
            [[maybe_unused]] const std::array<bool, N> own{(kept && cols.keep(first, end - first))...};
            while (reached < end) {
                const uint32_t row = reached++;
                f(Handle(ids[row]), cols.at(row)...);
            }
            if constexpr (kWay == Way::EndOfLoop)
                [&]<size_t... I>(std::index_sequence<I...>) { ((own[I] ? cols.settle(first) : void()), ...); }(std::index_sequence_for<Ts...>{});
        }
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_tracked(F&& f) {
    if (!tables_only()) return run_sparse<true>(f);
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        each_block(tb, rows, [&](uint32_t first, uint32_t place, uint32_t n) {
            const uint32_t block = place >> kBlockShift;
            for (uint32_t row = 0; row < n; ++row) f(Handle(ids[first + row]), cols.tracked(first, block, row)...);
        });
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_chunk(F&& f) {
    DV_CHECK(tables_only(), "each_chunk: every component must be stored in tables");
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Kept* const kept = w_->kept();
        if (kept) each_block(tb, rows, [&](uint32_t first, uint32_t, uint32_t n) { (cols.keep(first, n), ...); });
        const detail::AtEnd marks([&] {
            if (marks_visited(kept)) (cols.mark(rows), ...);
        });
        f(size_t(rows), static_cast<const Id*>(tb.ids), cols.values...);
    });
}

// A sparse component or exclusion is looked up for every entity.
template <class... Ts> template <bool Tracked, class F> void Query<Ts...>::run_sparse(F&& f) {
    refresh();
    Store& s = *w_->s_;
    // Structural changes made inside f are applied when the outermost iteration ends, even if f throws.
    struct Iterating {
        World* w;
        explicit Iterating(World* w) : w(w) { ++w->iterating_; }
        ~Iterating() {
            if (--w->iterating_ == 0) w->flush();
        }
    } guard(w_);
    constexpr std::array<uint32_t, N> sizes{detail::kStoredSize<std::remove_const_t<Ts>>...};
    std::array<Pool*, N> pools{};
    Kept* const kept = w_->kept();
    // The values of each type in tables, in the block that is walked.
    std::array<std::byte*, N> values{};
    for (size_t k = 0; k < N; ++k)
        if (sparse_[k]) pools[k] = &s.pools[size_t(s.meta[ids_[k]].pool)];

    // Visits one entity, unless a sparse requirement or exclusion rules it out; inlined, since both walks below call it for every row.
    auto visit = [&](Handle e, uint32_t block, uint32_t row, uint32_t slot) __attribute__((always_inline)) {
        // Each value, and its index in its pool or block.
        std::array<std::byte*, N> ptr{};
        std::array<uint32_t, N> at{};
        for (TypeId t : sparse_excl_)
            if (s.pool_get_at(s.pools[size_t(s.meta[t].pool)], slot)) return;
        for (size_t k = 0; k < N; ++k) {
            if (!sparse_[k]) {
                at[k] = row;
                ptr[k] = values[k] + size_t(row) * sizes[k];
                continue;
            }
            const int32_t i = s.pool_index_at(*pools[k], slot);
            if (i < 0) return;
            at[k] = uint32_t(i);
            ptr[k] = s.pool_at(*pools[k], at[k]);
        }
        [&]<size_t... I>(std::index_sequence<I...>) {
            if constexpr (Tracked) {
                auto arg = [&]<size_t K>(std::integral_constant<size_t, K>) -> decltype(auto) {
                    using T = std::tuple_element_t<K, std::tuple<Ts...>>;
                    T* value = reinterpret_cast<T*>(ptr[K]);
                    if constexpr (std::is_const_v<T>) return static_cast<T&>(*value);
                    else return sparse_[K] ? Mut<T>(value, &s, kept, *pools[K], at[K]) : Mut<T>(value, &s, kept, ids_[K], block, at[K]);
                };
                f(e, arg(std::integral_constant<size_t, I>{})...);
            } else {
                auto keep = [&]<class T>(size_t k) __attribute__((always_inline)) {
                    if constexpr (detail::kWrites<T>) kept->row(ids_[k], sparse_[k] ? at[k] >> kRowBits : block, at[k] & kRowMask);
                };
                if (kept) (keep.template operator()<Ts>(I), ...);
                auto mark = [&]<class T>(size_t k) __attribute__((always_inline)) {
                    if constexpr (detail::kWrites<T>) {
                        if (sparse_[k]) s.mark_member(*pools[k], at[k]);
                        else s.mark_row(block, at[k], ids_[k]);
                    }
                };
                const detail::AtEnd marks([&]() __attribute__((always_inline)) {
                    if (marks_visited(kept)) (mark.template operator()<Ts>(I), ...);
                });
                f(e, *reinterpret_cast<Ts*>(ptr[I])...);
            }
        }(std::index_sequence_for<Ts...>{});
    };

    Store::Seats seats{s};
    if (table_req_.empty() && !sparse_req_.empty()) {
        // Only sparse components: walk the smallest pool's owners.
        Pool* smallest = nullptr;
        for (TypeId t : sparse_req_) {
            Pool* p = &s.pools[size_t(s.meta[t].pool)];
            if (!smallest || p->count < smallest->count) smallest = p;
        }
        for (uint32_t i = 0; i < smallest->count; ++i) {
            const Id e = smallest->owner[i];
            const Store::Seat seat = seats(e);
            const uint32_t place = *seat.place;
            if (matches(s.loc_of(place).table)) visit(e, place >> kBlockShift, place & kRowMask, seat.slot);
        }
    } else {
        for (uint32_t ti : matched_) {
            const Table& tb = s.tables[ti];
            each_block(tb, tb.rows, [&](uint32_t first, uint32_t place, uint32_t n) {
                const uint32_t block = place >> kBlockShift;
                for (size_t k = 0; k < N; ++k)
                    if (!sparse_[k]) values[k] = s.meta[ids_[k]].blocks[block].values;
                for (uint32_t row = 0; row < n; ++row) visit(tb.ids[first + row], block, row, seats(tb.ids[first + row]).slot);
            });
        }
    }
}

} // namespace dv

DV_FIELDS(dv::ParentGone, parent)
DV_LOCAL(dv::ParentGone)
