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

// Write access that marks the component changed when it is written through.
template <class T> class Mut {
public:
    Mut(T* p, uint64_t* bits, uint64_t* summary, uint32_t index, uint32_t* col_flag, uint32_t* table_flag, uint32_t* any)
        : p_(p), bits_(bits), summary_(summary), index_(index), col_flag_(col_flag), table_flag_(table_flag), any_(any) {}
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
        mark_bit(bits_, summary_, index_);
        *col_flag_ = 1;
        if (table_flag_) *table_flag_ = 1;
        *any_ = 1;
    }
    T* p_;
    uint64_t* bits_;
    uint64_t* summary_;
    uint32_t index_;
    uint32_t* col_flag_;
    uint32_t* table_flag_;
    uint32_t* any_;
};

namespace detail {
// One component's column in a table, its addresses read once so that a loop over the rows can be inlined and vectorised.
template <class T> struct TableColumn {
    // A tag has no bytes: every row is the same place.
    static constexpr bool kTag = [] {
        using C = std::remove_const_t<T>;
        if constexpr (HasReflect<C>::value) return Reflect<C>::tag;
        else return std::is_empty_v<C>;
    }();

    TableColumn(Store& s, Table& t, Column& c)
        : values(reinterpret_cast<T*>(c.elem ? c.data : s.tag_dummy)), dirty(c.dirty), summary(c.summary), col_flag(&c.dirty_flag),
          table_flag(&t.dirty_flag), any(&s.any_dirty) {}

    DV_INLINE T& at(uint32_t row) const { return values[kTag ? 0 : row]; }
    // The row's value as each_tracked hands it out.
    DV_INLINE decltype(auto) tracked(uint32_t row) const {
        if constexpr (std::is_const_v<T>) return at(row);
        else return Mut<T>(&at(row), dirty, summary, row, col_flag, table_flag, any);
    }
    void mark(uint32_t rows) const {
        if constexpr (!std::is_const_v<T> && !kTag) {
            mark_all(dirty, summary, rows);
            *col_flag = 1;
            *table_flag = 1;
            *any = 1;
        }
    }

    T* values;
    uint64_t* dirty;
    uint64_t* summary;
    uint32_t* col_flag;
    uint32_t* table_flag;
    uint32_t* any;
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
    void reset_types() { type_cache_.clear(); }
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
    // The queued changes, leaving none.
    std::vector<StructChange> take_structure();
    bool destroy(Handle h);
    bool alive(Handle h) const { return s_->alive(h); }
    Handle handle(Id id) const { return s_->handle(id); }
    template <class T> bool set(Handle h, const T& v) { return set_raw(h, type<T>(), &v); }
    template <class T> bool add(Handle h) { return set_raw(h, type<T>(), nullptr); }
    template <class T> bool remove(Handle h) { return remove_raw(h, type<T>()); }
    template <class T> bool has(Handle h) { return s_->has(h, type<T>()); }
    template <class T> const T* get(Handle h) { return static_cast<const T*>(s_->get(h, type<T>())); }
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
    Arena* owned_arena_ = nullptr;
    std::unique_ptr<Payloads> payloads_;
    TypeId t_parent_gone_ = kNoType;
    std::vector<TypeId> type_cache_;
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
    uint32_t key = detail::type_key<T>();
    if (DV_LIKELY(key < type_cache_.size() && type_cache_[key] != kNoType)) return type_cache_[key];
    return resolve(key, &describe_registered<T>);
}

template <class T> TypeId World::component(Storage storage, uint32_t flags) {
    TypeDesc d = describe<T>({}, storage);
    d.flags |= flags;
    uint32_t key = detail::type_key<T>();
    remember(key, &describe_registered<T>, deferred_ ? bound_or_queued(d, key) : component(d));
    return type_cache_[key];
}

// One lookup: the element's slot finds its row and its pool entry.
template <class T> Mut<T> World::write(Handle h) {
    TypeId t = type<T>();
    uint32_t s = s_->slot_of(h);
    const char* name = t < s_->meta.n ? s_->type(t).name.p : "unbound type";
    DV_CHECK(s && t < s_->meta.n, "write: element has no %s", name);
    const TypeMeta m = s_->meta[t];
    if (m.pool >= 0) {
        Pool& p = s_->pools[m.pool];
        int32_t at = s_->pool_index_at(p, s);
        DV_CHECK(at >= 0, "write: element has no %s", name);
        return Mut<T>(reinterpret_cast<T*>(p.data + size_t(at) * p.elem), p.dirty, p.summary, uint32_t(at), &p.dirty_flag, nullptr, &s_->any_dirty);
    }
    const Loc& r = s_->loc_at(s);
    int16_t ci = s_->col_index[size_t(r.table) * s_->stride + t];
    DV_CHECK(ci >= 0, "write: element has no %s", name);
    Table& tb = s_->tables[r.table];
    Column& c = tb.cols[ci];
    return Mut<T>(reinterpret_cast<T*>(c.data + size_t(r.row) * c.elem), c.dirty, c.summary, r.row, &c.dirty_flag, &tb.dirty_flag, &s_->any_dirty);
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
            f(tb, tb.rows, detail::TableColumn<Ts>(s, tb, tb.cols[at[ids_[I]]])...);
        }(std::index_sequence_for<Ts...>{});
    }
}

template <class... Ts> template <class F> void Query<Ts...>::each(F&& f) {
    if (!tables_only()) return run_sparse<false>(f);
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        const uint32_t* slots = tb.slots;
        for (uint32_t row = 0; row < rows; ++row) f(Handle{ids[row], slots[row]}, cols.at(row)...);
        (cols.mark(rows), ...);
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_tracked(F&& f) {
    if (!tables_only()) return run_sparse<true>(f);
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        const uint32_t* slots = tb.slots;
        for (uint32_t row = 0; row < rows; ++row) f(Handle{ids[row], slots[row]}, cols.tracked(row)...);
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_chunk(F&& f) {
    DV_CHECK(tables_only(), "each_chunk: every component must be stored in tables");
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        f(size_t(rows), static_cast<const Id*>(tb.ids), cols.values...);
        (cols.mark(rows), ...);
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
    constexpr std::array<bool, N> writable{!std::is_const_v<Ts>...};
    std::array<Pool*, N> pools{};
    for (size_t k = 0; k < N; ++k)
        if (sparse_[k]) pools[k] = &s.pools[size_t(s.meta[ids_[k]].pool)];
    std::byte* tag = s.tag_dummy;

    // Visits one element, unless a sparse requirement or exclusion rules it out.
    auto visit = [&](Table& tb, const std::array<Column*, N>& cols, uint32_t row) {
        Id e = tb.ids[row];
        uint32_t es = tb.slots[row];
        std::array<std::byte*, N> ptr{};
        std::array<int32_t, N> at{};
        for (TypeId t : sparse_excl_)
            if (s.pool_get_at(s.pools[size_t(s.meta[t].pool)], es)) return;
        for (size_t k = 0; k < N; ++k) {
            if (!sparse_[k]) {
                ptr[k] = cols[k]->elem ? cols[k]->data + size_t(row) * cols[k]->elem : tag;
                continue;
            }
            int32_t i = s.pool_index_at(*pools[k], es);
            if (i < 0) return;
            at[k] = i;
            ptr[k] = pools[k]->elem ? pools[k]->data + size_t(i) * pools[k]->elem : tag;
        }
        [&]<size_t... I>(std::index_sequence<I...>) {
            if constexpr (Tracked) {
                auto arg = [&]<size_t K>(std::integral_constant<size_t, K>) -> decltype(auto) {
                    using T = std::tuple_element_t<K, std::tuple<Ts...>>;
                    if constexpr (std::is_const_v<T>) {
                        return static_cast<const T&>(*reinterpret_cast<T*>(ptr[K]));
                    } else if (sparse_[K]) {
                        Pool* p = pools[K];
                        return Mut<T>(reinterpret_cast<T*>(ptr[K]), p->dirty, p->summary, uint32_t(at[K]), &p->dirty_flag, nullptr, &s.any_dirty);
                    } else {
                        Column* c = cols[K];
                        return Mut<T>(reinterpret_cast<T*>(ptr[K]), c->dirty, c->summary, row, &c->dirty_flag, &tb.dirty_flag, &s.any_dirty);
                    }
                };
                f(Handle{e, es}, arg(std::integral_constant<size_t, I>{})...);
            } else {
                f(Handle{e, es}, *reinterpret_cast<Ts*>(ptr[I])...);
                for (size_t k = 0; k < N; ++k) {
                    if (!writable[k]) continue;
                    if (sparse_[k] && pools[k]->elem) {
                        mark_bit(pools[k]->dirty, pools[k]->summary, uint32_t(at[k]));
                        pools[k]->dirty_flag = 1;
                        s.any_dirty = 1;
                    } else if (!sparse_[k] && cols[k]->elem) {
                        mark_bit(cols[k]->dirty, cols[k]->summary, row);
                        cols[k]->dirty_flag = 1;
                        tb.dirty_flag = 1;
                        s.any_dirty = 1;
                    }
                }
            }
        }(std::index_sequence_for<Ts...>{});
    };
    auto columns = [&](uint32_t ti) {
        std::array<Column*, N> cols{};
        Table& tb = s.tables[ti];
        for (size_t k = 0; k < N; ++k)
            if (!sparse_[k]) cols[k] = &tb.cols[s.col_index[size_t(ti) * s.stride + ids_[k]]];
        return cols;
    };

    if (table_req_.empty() && !sparse_req_.empty()) {
        // Only sparse components: walk the smallest pool's owners.
        Pool* smallest = nullptr;
        for (TypeId t : sparse_req_) {
            Pool* p = &s.pools[size_t(s.meta[t].pool)];
            if (!smallest || p->count < smallest->count) smallest = p;
        }
        for (uint32_t i = 0; i < smallest->count; ++i) {
            const Loc& r = s.loc_at(smallest->owner_slot[i]);
            if (!matches(r.table)) continue;
            visit(s.tables[r.table], columns(r.table), r.row);
        }
    } else {
        for (uint32_t ti : matched_) {
            Table& tb = s.tables[ti];
            uint32_t rows = tb.rows;
            if (!rows) continue;
            auto cols = columns(ti);
            for (uint32_t row = 0; row < rows; ++row) visit(tb, cols, row);
        }
    }
}

} // namespace dv

DV_FIELDS(dv::ParentGone, parent)
DV_LOCAL(dv::ParentGone)
