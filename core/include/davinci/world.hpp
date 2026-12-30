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
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/kept.hpp"
#include "davinci/plan.hpp"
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

// How often a system runs: every step unless it says otherwise. Seconds count from when it was added, set or last ran.
struct HowOften {
    bool once = false;
    double seconds = 0;
    constexpr bool operator==(const HowOften&) const = default;
};
constexpr HowOften once() { return {true, 0}; }
constexpr HowOften once_after(double seconds) { return {true, seconds}; }
constexpr HowOften every(double seconds) { return {false, seconds}; }

// Whether an observer also hears, once for each entity, what is already there when it is added.
enum class Existing : uint8_t { Skip, Hear };
constexpr Existing also_existing = Existing::Hear;

// A system that runs beside the steps, on a copy of the ECS, until it returns (copy.hpp); any other runs in them.
struct Asynchronous {
    // So that {} is a HowOften and never this.
    explicit constexpr Asynchronous(int) {}
};
constexpr Asynchronous asynchronous{0};

// Write access that marks the component changed when it is written through; with a Kept, the old value is kept first.
template <class T> class Mut {
public:
    // The value in a row of a block, or at an index in a pool.
    Mut(T* p, Store* s, TypeId type, uint32_t block, uint32_t row, Kept* kept = nullptr)
        : p_(p), dirty_(s->meta.data[type].blocks[block].dirty), store_(s), kept_(kept), type_(type), at_(row), block_(block) {}
    Mut(T* p, Store* s, const Pool& pool, uint32_t index, Kept* kept = nullptr)
        : p_(p), dirty_(pool.dirty), store_(s), kept_(kept), type_(pool.type), at_(index), block_(index >> kRowBits) {}
    // Nothing to write: what try_write gives when the component isn't there.
    Mut() = default;
    explicit operator bool() const { return p_ != nullptr; }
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
        if (DV_UNLIKELY(kept_ != nullptr)) kept_->row(type_, block_, at_ & kRowMask);
        set_bit(dirty_, at_);
        store_->mark_block(block_, type_);
    }
    T* p_ = nullptr;
    uint64_t* dirty_ = nullptr;
    Store* store_ = nullptr;
    Kept* kept_ = nullptr;
    TypeId type_ = kNoType;
    uint32_t at_ = 0, block_ = 0;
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

    TableColumn(Store& s, const Table& t, uint32_t column)
        : values(reinterpret_cast<T*>(t.cols[column].elem ? t.cols[column].data : s.tag_dummy)), store(&s), table(&t), type(t.types[column]) {}

    DV_INLINE T& at(uint32_t row) const { return values[kTag ? 0 : row]; }
    // A value as each_tracked hands it out, in a row of a block and that block's first row in the table.
    DV_INLINE decltype(auto) tracked(uint32_t first, uint32_t block, uint32_t row, Kept* kept) const {
        if constexpr (std::is_const_v<T>) return at(first + row);
        else return Mut<T>(&at(first + row), store, type, block, row, kept);
    }
    void mark(uint32_t rows) const {
        if constexpr (kWrites<T>) store->mark_rows(*table, type, rows);
    }

    T* values;
    Store* store;
    const Table* table;
    TypeId type;
};
} // namespace detail

class World;
class Payloads;
class AsyncRun;
class AsyncSystems;
class Copy;
struct CopyStart;
// Makes an asynchronous system run (copy.hpp); none while it can't, and then it is asked again in the next step.
using AsyncStart = std::function<std::unique_ptr<AsyncRun>(const CopyStart&)>;

// The plain function that is the code of a system or an observer, and how many it takes of a world, an entity and a value; or what makes the system, if it takes queries.
struct PlainCode {
    void* at = nullptr;
    uint8_t takes = 0;
    std::shared_ptr<QuerySystem> (*queries)(void* at) = nullptr;
};

// The plain function that `fn` is, if it is one.
template <class... Given, class F> PlainCode plain_function(const F& fn) {
    using Plain = void (*)(Given...);
    constexpr bool kPlain = std::is_convertible_v<const F&, Plain>;
#ifdef DV_AGENT_CODE
    static_assert(kPlain, "the code of a system or an observer is a plain function that returns nothing and takes queries, (World&), (World&, Id) or (World&, Id, const T&). It can't capture anything: keep the value in a component, or find the entity in the function with single<T>() or a query");
#endif
    if constexpr (kPlain) return {reinterpret_cast<void*>(static_cast<Plain>(fn)), sizeof...(Given)};
    else return {};
}

// The code of a system or an observer. Agents' code hands in plain functions: a process that starts again finds those by name, but not what a lambda captured.
template <class... Given> class Function {
public:
    template <class F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, Function> && std::is_invocable_v<F&, Given...>)
    Function(F&& fn) : Function(plain_function<Given...>(fn), std::forward<F>(fn)) {}
    // For a plain function that `run` calls.
    template <class F> Function(PlainCode plain, F&& run) : plain_(plain), run_(std::forward<F>(run)) {}
    void operator()(Given... given) const { run_(given...); }
    // The plain function handed in, if it was one.
    PlainCode plain() const { return plain_; }

private:
    PlainCode plain_;
    std::function<void(Given...)> run_;
};
using SystemFn = Function<World&>;
using EntityFn = Function<World&, Id>;

// Memory that is written by whoever uses it, so growing doesn't fill it with zeros first.
template <class T> struct Unfilled : std::allocator<T> {
    template <class U> struct rebind { using other = Unfilled<U>; };
    template <class U> void construct(U* p) { ::new (static_cast<void*>(p)) U; }
};
using PackedEvents = std::vector<std::byte, Unfilled<std::byte>>;

// What an observer hears in one call: one thing that happened, or events of its type that stand in a row.
struct HeardRow {
    Id id;
    const void* value = nullptr;
    // The packed events after this one, which it hears too as long as nobody's part in them changes.
    const std::byte *next = nullptr, *end = nullptr;
    TypeId type = kNoType;
    uint64_t systems_version = 0;
    Author author{};
    // Goes to the next event, if this call hears it.
    bool advance(World& w);
};

// The code of an observer: f(World&, Id, const void*), called for each thing in a row.
class ObserverFn {
public:
    template <class F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, ObserverFn> && std::is_invocable_v<F&, World&, Id, const void*>)
    ObserverFn(F&& fn) : ObserverFn(plain_function<World&, Id, const void*>(fn), std::forward<F>(fn)) {}
    // For a plain function that `fn` calls.
    template <class F> ObserverFn(PlainCode plain, F&& fn)
        : plain_(plain), run_([fn = std::forward<F>(fn)](World& w, HeardRow& row) {
              do fn(w, row.id, row.value);
              while (row.advance(w));
          }) {}
    void operator()(World& w, HeardRow& row) const { run_(w, row); }
    // The plain function handed in, if it was one.
    PlainCode plain() const { return plain_; }

private:
    PlainCode plain_;
    std::function<void(World&, HeardRow&)> run_;
};

namespace detail {
// Whose code this is compiled for: agents' has templates of its own, by whose names a process that starts again finds them.
#ifdef DV_AGENT_CODE
using CodeOf = struct Agents;
#else
using CodeOf = struct DaVinci;
#endif
} // namespace detail

// The code of a system: a function of the World, or of its queries, as [](Query<Pos, const Vel> moving, Commands& c). Others run beside that one, so it must not capture the World or state it shares with another system.
struct SystemCode {
    template <class F, class By = detail::CodeOf>
        requires(!std::is_same_v<std::remove_cvref_t<F>, SystemCode>)
    SystemCode(F&& fn) {
        using Code = std::decay_t<F>;
        if constexpr (std::is_invocable_v<Code&, World&>) {
            alone = std::make_shared<const SystemFn>(std::forward<F>(fn));
        } else {
            static_assert(detail::Params<Code>::kTaken, "a system takes World&, or queries by value and at most one Commands&");
            with_queries = detail::Params<Code>::template plain<By>(fn);
            queries = [fn = Code(std::forward<F>(fn))] { return detail::Params<Code>::system(fn); };
        }
    }
    SystemCode(std::shared_ptr<QuerySystem> made) : queries([made = std::move(made)] { return made; }) {}
    PlainCode plain() const { return alone ? alone->plain() : with_queries; }
    // One of the two: the function of the World, or what makes a system of the other, with its queries.
    std::shared_ptr<const SystemFn> alone;
    std::function<std::shared_ptr<QuerySystem>()> queries;
    PlainCode with_queries;
};

namespace detail {
// An observer's code behind the one signature the world calls it by: told a T, or only the entity.
template <class T, class F> ObserverFn with_value(F&& fn) {
    const PlainCode plain = plain_function<World&, Id, const T&>(fn);
    return {plain, [fn = std::forward<F>(fn)](World& w, Id id, const void* value) { fn(w, id, *static_cast<const T*>(value)); }};
}
template <class F> ObserverFn with_entity(F&& fn) {
    const PlainCode plain = plain_function<World&, Id>(fn);
    return {plain, [fn = std::forward<F>(fn)](World& w, Id id, const void*) { fn(w, id); }};
}
} // namespace detail

// A C++ type this world cannot bind gets a placeholder number of its own; reads find nothing and writes are reported.
constexpr TypeId kUnboundBase = 0xF0000000u;
DV_INLINE bool unbound(TypeId t) { return t >= kUnboundBase && t != kNoType; }

// Raised for each child of a deleted element, on every device that applies the delete.
struct ParentGone {
    Id parent;
};

// The machine whose tree a call is about, by its entity.
struct Machine {
    Id id;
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

// An event as it was raised; its bytes are valid while it is being read.
struct RaisedEvent {
    TypeId type = kNoType;
    Id id;
    uint64_t step = 0;
    std::span<const std::byte> bytes;
};

// A change to the store's structure a deferred world queued instead of making, for the process that owns the store; an event, for it to emit.
struct StructChange {
    // Ask: the next of take_asks().
    enum class Kind : uint8_t { Create, Destroy, Set, Remove, Parent, Copy, Twin, Register, Event, ToFront, PlaceAbove, Ask };
    Kind kind = Kind::Create;
    // The entity; Create, Copy, Twin: the id reserved for the new one.
    Id id;
    // Create, Parent, Copy; a Twin goes under the parent of the one it copies.
    Id parent;
    // Copy, Twin: the entity copied; PlaceAbove: the sibling it goes above, none for the bottom.
    Id source;
    // Set, Remove, Event; Register: the placeholder the deferred world uses until it rebinds.
    TypeId type = kNoType;
    // Set: whether the value replaces one that is there, or only starts a new component.
    bool has_value = false;
    // Create: each component's type and value, as a Writer's u32 and bytes.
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
uint32_t next_list_key();
template <class... Ts> uint32_t list_key() {
    static const uint32_t key = next_list_key();
    return key;
}
template <class... Ts> constexpr bool kAllDifferent = true;
template <class T, class... Ts> constexpr bool kAllDifferent<T, Ts...> = !(std::is_same_v<T, Ts> || ...) && kAllDifferent<Ts...>;
} // namespace detail

class QueryBase {
public:
    size_t count();

protected:
    QueryBase(World* w, std::vector<TypeId> table_req, std::vector<TypeId> sparse_req);
    void refresh();
    bool matches(uint32_t table) const;
    bool tables_only() const { return sparse_req_.empty() && sparse_excl_.empty(); }
    // What code in a loop changes through the world is done when the outermost loop ends, also if it throws; the loops of a system's own queries have no world here.
    struct Iterating {
        World* w;
        explicit Iterating(World* world);
        ~Iterating();
    };
    // f(seat) for each entity that matches, in a query with sparse components or exclusions.
    template <class F> void each_match(F&& f);
    // Keeps the values of the types that a loop may write, of n, in every entity that matches.
    void keep_matches(Kept& kept, const TypeId* types, const bool* written, size_t n);
    std::vector<Id> matching();

    World* w_;
    std::vector<TypeId> table_req_, sparse_req_, table_excl_, sparse_excl_;
    std::vector<uint32_t> matched_;
    size_t seen_ = 0;
    // One that a system takes, and that system's Commands, if it takes them.
    bool taken_ = false;
    Commands* commands_ = nullptr;
    friend class World;
    template <class F, class... Ps> friend class detail::QuerySystemOf;
};

template <class... Ts> class Query : public QueryBase {
public:
    static constexpr size_t N = sizeof...(Ts);

    template <class X> Query& without();

    // f(Id, Ts&...). Non-const components are marked changed for every entity visited; in agents' code, for those it left different.
    template <class F> void each(F&& f);
    // f(Id, Mut<T> or const T&...). Only components written through Mut are marked changed.
    template <class F> void each_tracked(F&& f);
    // f(n, ids, T*...) once per run of rows, for bulk operations over whole columns; non-const columns are marked as each() marks them.
    template <class F> void each_chunk(F&& f);
    // As each(), with many entities or much work split over the machine's threads. f touches only what it is given and its system's Commands.
    template <class F> void par_each(F&& f);

private:
    friend class World;
    template <class F, class... Ps> friend class detail::QuerySystemOf;
    Query(World* w, std::vector<TypeId> table_req, std::vector<TypeId> sparse_req, std::array<TypeId, N> ids, std::array<bool, N> sparse)
        : QueryBase(w, std::move(table_req), std::move(sparse_req)), ids_(ids), sparse_(sparse) {}
    // In agents' code, before a loop's first row; out of line, so that the loops stay as they are and compile fast.
    void keep();
    // f(detail::TableColumn<Ts>...) of a matching table.
    template <class F> void with_columns(uint32_t table, F&& f);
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
    // The measured seconds since this machine's last step; 0 in its first, and in the first after skip_time.
    double step_seconds() const { return s_->step_seconds; }
    // The time since the last step and the last frame doesn't count, as for an app that comes back from the background.
    void skip_time() {
        stepped_at_.reset();
        shown_.reset();
    }
    // The time a frame is drawn for, in seconds of a steady clock: an iPad steps with its display, so its frames say how often.
    void shown_at(double seconds);
    // How long a step took of late by those times; 0 until two frames gave theirs.
    double usual_step_seconds() const { return usual_step_; }
    // The board's step: the node's own count; on an iPad, the latest node step it applied.
    uint64_t board_step() const { return follows_registry_ ? board_step_ : s_->step; }
    void set_board_step(uint64_t step) {
        // A main node that started again counts on from what it had saved, its live values too.
        if (step < board_step_) live_step_ = step;
        board_step_ = step;
    }
    // On an iPad, the newest node step a live value came with, which may not be whole here yet: for drawing only.
    uint64_t live_step() const { return live_step_; }
    void raise_live_step(uint64_t step) { live_step_ = std::max(live_step_, step); }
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
    void reset_types() {
        std::fill(type_cache_.begin(), type_cache_.end(), kNoType);
        forget_lists();
        ++code_version_;
    }
    // Types this world could not bind are looked up again after the registry grows; their observers move with them.
    void rebind_types();
    // Converts the values of an older layout to a newer one by field name; false if any cannot convert.
    bool convert_values(TypeId from, TypeId to);

    Id create(Id parent = {}) { return create_raw(parent, {}); }
    // As create() and then set() for each value, with the entity's row written once. By value, as they may be read from rows that move.
    template <class T, class... Ts> Id create(Id parent, T first, Ts... rest) {
        static_assert(detail::kAllDifferent<T, Ts...>, "create: each component once");
        const uint32_t key = detail::list_key<T, Ts...>();
        if (const uint32_t list = known_list(key)) {
            const ComponentValue values[] = {{kNoType, &first}, {kNoType, &rest}...};
            return s_->create(parent, list, values);
        }
        const ComponentValue values[] = {{type<T>(), &first}, {type<Ts>(), &rest}...};
        return create_raw(parent, values, key);
    }
    Id create_raw(Id parent, std::span<const ComponentValue> values);
    // As create(), with an id reserved elsewhere; false if the id is taken.
    bool create_with_id(Id id, Id parent = {}, std::span<const ComponentValue> values = {});

    // Deferred, as agent code's world is: reads and value writes in place, structural changes queued for the owner.
    void set_deferred(bool on);
    bool deferred() const { return deferred_; }
    // The queued changes, leaving none.
    std::vector<StructChange> take_structure();
    // Whether this turn removed the component, which is there to read until the turn has ended.
    bool removed_in_turn(Id id, TypeId t) const { return !removed_.empty() && removed_.contains({id.v, t}); }
    // An entity's place among its siblings, for the owner to change (order::to_front, order::place_above).
    bool reorder(StructChange::Kind kind, Id id, Id above = {}) {
        queue(kind, id).source = above;
        return true;
    }
    // The end of a turn of agents' code: of what it was handed to write, only what it left different stays marked as changed.
    void end_turn() { kept_.compare(); }
    bool destroy(Handle h);
    bool alive(Handle h) const { return s_->alive(h); }
    template <class T> bool set(Handle h, const T& v) { return set_raw(h, type<T>(), &v); }
    // Starts from T's own defaults; one that is there keeps its value.
    template <class T> bool add(Handle h) {
        const T start{};
        return add_raw(h, type<T>(), &start);
    }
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
    // As write(), if the entity and the component are there.
    template <class T> Mut<T> try_write(Handle h);
    // The one entity with a T; none if there are none or several.
    template <class T> Id single();
    bool set_raw(Handle h, TypeId t, const void* value);
    bool add_raw(Handle h, TypeId t, const void* start);
    bool remove_raw(Handle h, TypeId t);
    void touch(Handle h, TypeId t);
    bool set_parent(Handle h, Handle parent);
    // An event for the element, heard in this world; a deferred world queues it for the process that owns the store. E is a board type.
    template <class E> bool send(Handle target, const E& e) { return send_raw(target, type<E>(), &e, sizeof(E)); }
    bool send_raw(Handle target, TypeId t, const void* data, size_t size);

    Id parent(Handle h) const { return s_->parent(h); }
    Kids kids(Handle h) const { return s_->kids(h); }
    template <class F> void children(Handle h, F&& f) const { s_->children(h, std::forward<F>(f)); }
    // Under the parent of the one it copies.
    Id copy(Id id);
    Id copy(Id id, Id parent);
    // The copy's root takes `root`, reserved elsewhere; its descendants get fresh ids. None if `root` is taken.
    Id copy_as(Id source, Id parent, Id root);

    template <class... Ts> Query<Ts...> query();

    using SystemFn = dv::SystemFn;
    // A step's four parts, in this order; a system in Observers runs once a round, before the round's changes are collected.
    enum class Phase : uint8_t { Receive, Systems, Observers, Publish };
    // Where a system goes: last in its phase, or beside another, whose phase it joins.
    struct Place {
        Phase phase = Phase::Systems;
        std::string beside;
        bool before = false;
        bool operator==(const Place&) const = default;
    };
    // Last in Systems, before agents' code. A name belongs to one system at a time; one that runs once is gone after it ran.
    void system(std::string name, SystemCode fn, HowOften how_often, Author author = {});
    void system(std::string name, SystemCode fn, Author author = {}) { system(std::move(name), std::move(fn), HowOften{}, author); }
    // Last in the phase.
    void system(Phase phase, std::string name, SystemCode fn, HowOften how_often, Author author = {});
    void system(Phase phase, std::string name, SystemCode fn, Author author = {}) { system(phase, std::move(name), std::move(fn), HowOften{}, author); }
    // Beside the steps, on a thread of its own; it starts from the top each time it is switched on or started from the library.
    void system(std::string name, SystemFn fn, Asynchronous, Author author = {});
    // Writes what asynchronous systems handed in, after every other system of the step; one placed after it comes right before it.
    static constexpr const char* kRunning = "dv.running";
    // Starts one of DaVinci's own from its library, also an observer, at its place there and as DaVinci adds it; false if none by this name is stopped.
    bool system(const std::string& name);
    // Agents' code: where `place` says, last in Systems if it doesn't, so after all of DaVinci's own, also after one added later.
    void agent_system(std::string name, SystemCode fn, HowOften how_often, Author author, const Place& place, Id entity = {});
    void agent_system(std::string name, SystemCode fn, HowOften how_often, Author author = {}) { agent_system(std::move(name), std::move(fn), how_often, author, Place{}); }
    void agent_system(std::string name, SystemCode fn, Author author = {}) { agent_system(std::move(name), std::move(fn), HowOften{}, author); }
    // A system of one entity, which it is given in the call and goes away with.
    void system(Id entity, std::string name, EntityFn fn, HowOften how_often = {}, Author author = {});
    // Before the named system in its phase, or last in Systems when no system has that name.
    void system_before(const std::string& before, std::string name, SystemCode fn, HowOften how_often, Author author = {});
    void system_before(const std::string& before, std::string name, SystemCode fn, Author author = {}) {
        system_before(before, std::move(name), std::move(fn), HowOften{}, author);
    }
    // After the named system in its phase, or first in Systems when no system has that name.
    void system_after(const std::string& after, std::string name, SystemCode fn, HowOften how_often, Author author = {});
    void system_after(const std::string& after, std::string name, SystemCode fn, Author author = {}) {
        system_after(after, std::move(name), std::move(fn), HowOften{}, author);
    }
    // New code for a system, which keeps its place, its settings and its author.
    void replace_system(const std::string& name, SystemCode fn);
    // An agent's code for a system, whose system it is from then on; one of DaVinci's own stays in the library, stopped. False for a name neither has.
    bool replace_system(const std::string& name, SystemCode fn, Author author);
    void set_how_often(const std::string& name, HowOften how_often);
    // Every step for a name no system has.
    HowOften how_often(const std::string& name) const;
    // The step its seconds count from: when it was added, set or last ran. A board that opens again puts it back.
    uint64_t counts_from(const std::string& name) const;
    void set_counts_from(const std::string& name, uint64_t step);
    void enable_system(const std::string& name, bool on);
    // Out of the step for good; one of DaVinci's own leaves the library too, as when what it belongs to closes.
    void remove_system(const std::string& name);
    bool has_system(const std::string& name) const;
    // Out of the step: an agent's is gone, one of DaVinci's own stays in the library, stopped, also when it is added only later.
    void stop_system(const std::string& name);
    void stop_observer(const std::string& name);
    // The names of DaVinci's own that were stopped, or replaced, and not started again.
    const std::vector<std::string>& stopped_systems() const { return stopped_systems_; }
    const std::vector<std::string>& stopped_observers() const { return stopped_observers_; }
    struct LibraryInfo {
        std::string name;
        Phase phase = Phase::Systems;
        bool observer = false;
        bool runs = true;
        bool operator==(const LibraryInfo&) const = default;
    };
    // All of DaVinci's own systems and observers, whether they run or not, in the order a step runs them.
    std::vector<LibraryInfo> library() const;
    // Whether DaVinci's library holds a system by this name, running or not.
    bool in_library(const std::string& name) const { return find_own(name) != systems_->end(); }
    // Switches everything with this author on or off, systems and observers, also what it adds later; 0 is DaVinci itself and stays on.
    void enable_author(uint16_t agent, bool on);
    bool author_enabled(uint16_t agent) const { return std::find(authors_off_.begin(), authors_off_.end(), agent) == authors_off_.end(); }
    const std::vector<uint16_t>& authors_off() const { return authors_off_; }

    struct SystemInfo {
        std::string name;
        Phase phase = Phase::Systems;
        HowOften how_often;
        // Its own switch; its author's is beside it.
        bool on = true, author_on = true;
        Author author;
        // Agents' code only: it crashed or no longer loads, and stays off until it's replaced.
        bool crashed = false;
        // The one it belongs to, if any.
        Id entity;
        // Runs beside the steps, on a copy; how many steps were done when it last pulled and pushed, 0 if never.
        bool asynchronous = false;
        uint64_t last_pull = 0, last_push = 0;
        bool operator==(const SystemInfo&) const = default;
    };
    // Every system in the order a step runs them.
    std::vector<SystemInfo> systems() const;
    // The same calls for the tree of a machine, where the systems and observers in it run over that tree only; the main node's own is this world (lib/tree_systems.cpp).
    bool system(Machine machine, const std::string& name);
    void set_how_often(Machine machine, const std::string& name, HowOften how_often);
    void enable_system(Machine machine, const std::string& name, bool on);
    void remove_system(Machine machine, const std::string& name);
    std::vector<SystemInfo> systems(Machine machine);
    // Agents' code only: a system or an observer of its own for the tree of a machine, compiled for that machine.
    void system(Machine machine, std::string name, SystemCode fn, HowOften how_often = {});
    void system(Machine machine, std::string name, SystemFn fn, Asynchronous);
    void replace_system(Machine machine, const std::string& name, SystemCode fn);
    template <class E, class F> void on(Machine machine, std::string name, F&& fn) {
        observe(machine, type<E>(), std::move(name), detail::with_value<E>(std::forward<F>(fn)));
    }
    // Goes up whenever a system or an observer comes, goes or changes, or the step that a system's seconds count from.
    uint64_t systems_version() const { return systems_version_; }
    // What a world that runs no systems itself, as agents' code's, says of the board's.
    struct Mirrored {
        std::vector<SystemInfo> systems;
        std::vector<LibraryInfo> library;
        // Agents' observers, by name.
        std::vector<std::string> observers;
        std::vector<uint16_t> authors_off;
    };
    void mirror_systems(Mirrored board);
    // Called by a running system that couldn't do its work now: it stays due and runs again in the next step.
    void still_due() { still_due_ = true; }
    // Whether the system that is running runs once.
    bool runs_once() const { return runs_once_; }
    void set_crashed(const std::string& name, bool crashed);

    using ObserverFn = dv::ObserverFn;
    // What an observer hears: an event, or that an entity got a component, that its value changed, or that it lost one.
    enum class Hears : uint8_t { Event, Added, Changed, Removed };
    struct ObserverSettings {
        // The one entity it belongs to and goes away with; none: it hears every entity.
        Id entity;
        Existing existing = Existing::Skip;
        Author author;
        // For agents' code, so none of DaVinci's own.
        bool agents = false;
    };
    // An observer of a type known only by its number, as agents' code's is. It is told the event, the new value or the last one; for Added, nothing.
    void observe(Hears what, TypeId t, std::string name, ObserverFn fn, ObserverSettings settings);
    // An event's, in the tree of a machine.
    void observe(Machine machine, TypeId t, std::string name, ObserverFn fn);

    // f(World&, Id, const E&) for each event of type E emitted this step. On a copy it listens there; for one on the board, hand in a system that runs once and adds it.
    template <class E, class F> void on(Id entity, std::string name, F&& fn, Author author = {}) {
        observe(Hears::Event, type<E>(), std::move(name), detail::with_value<E>(std::forward<F>(fn)), {entity, Existing::Skip, author});
    }
    template <class E, class F> void on(std::string name, F&& fn, Author author = {}) { on<E>(Id{}, std::move(name), std::forward<F>(fn), author); }
    template <class E, class F> void on(F&& fn, Author author = {}) { on<E>(Id{}, {}, std::forward<F>(fn), author); }
    // f(World&, Id) when an entity gets a T.
    template <class T, class F> void on_add(Id entity, std::string name, F&& fn, Existing existing = Existing::Skip, Author author = {}) {
        observe(Hears::Added, type<T>(), std::move(name), detail::with_entity(std::forward<F>(fn)), {entity, existing, author});
    }
    template <class T, class F> void on_add(std::string name, F&& fn, Existing existing = Existing::Skip, Author author = {}) {
        on_add<T>(Id{}, std::move(name), std::forward<F>(fn), existing, author);
    }
    template <class T, class F> void on_add(F&& fn, Author author = {}) { on_add<T>(Id{}, {}, std::forward<F>(fn), Existing::Skip, author); }
    // f(World&, Id, const T&) when a T is new to its entity or its value is really different, not when code only visited it. Handed in by a turn, it doesn't hear that turn's own writes to a T that was there.
    template <class T, class F> void on_set(Id entity, std::string name, F&& fn, Existing existing = Existing::Skip, Author author = {}) {
        observe(Hears::Changed, type<T>(), std::move(name), detail::with_value<T>(std::forward<F>(fn)), {entity, existing, author});
    }
    template <class T, class F> void on_set(std::string name, F&& fn, Existing existing = Existing::Skip, Author author = {}) {
        on_set<T>(Id{}, std::move(name), std::forward<F>(fn), existing, author);
    }
    template <class T, class F> void on_set(F&& fn, Author author = {}) { on_set<T>(Id{}, {}, std::forward<F>(fn), Existing::Skip, author); }
    // f(World&, Id, const T&) with the last value, when an entity loses its T or is deleted.
    template <class T, class F> void on_remove(Id entity, std::string name, F&& fn, Author author = {}) {
        observe(Hears::Removed, type<T>(), std::move(name), detail::with_value<T>(std::forward<F>(fn)), {entity, Existing::Skip, author});
    }
    template <class T, class F> void on_remove(std::string name, F&& fn, Author author = {}) {
        on_remove<T>(Id{}, std::move(name), std::forward<F>(fn), author);
    }
    template <class T, class F> void on_remove(F&& fn, Author author = {}) { on_remove<T>(Id{}, {}, std::forward<F>(fn), author); }
    void remove_observer(const std::string& name);
    bool has_observer(const std::string& name) const;

    // What a turn of agents' code, or an asynchronous system on its copy, asks of the systems and observers, for the process that runs them.
    struct SystemAsk {
        enum class Kind : uint8_t { Add, Start, Replace, SetHowOften, Enable, Remove, EnableAuthor, Observe, RemoveObserver };
        Kind kind = Kind::Add;
        std::string name;
        // The plain function handed in.
        PlainCode code;
        Place place;
        HowOften how_often;
        // Add: it runs beside the steps.
        bool asynchronous = false;
        // Enable, EnableAuthor: on or off; EnableAuthor: whom.
        bool on = true;
        uint16_t agent = 0;
        // The one it belongs to, if any.
        Id entity;
        // The machine whose tree it is for, if not this one's.
        Id machine;
        // Observe.
        Hears hears = Hears::Event;
        TypeDesc type;
        Existing existing = Existing::Skip;
    };
    // What was asked, leaving none.
    std::vector<SystemAsk> take_asks() { return std::exchange(asks_, {}); }

    template <class E> void emit(Id id, const E& e) {
        const TypeId t = type<E>();
        if (DV_UNLIKELY(deferred_ || t != raised_type_ || raised_names_)) return emit_raw(t, id, &e, sizeof(E));
        std::memcpy(add_event({t, sizeof(E), id, board_step()}), &e, sizeof(E));
    }
    // An event is tagged with the board step it was sent at: now for one emitted here, else its sender's.
    void emit_raw(TypeId t, Id id, const void* data, size_t size) { emit_raw(t, id, data, size, board_step()); }
    void emit_raw(TypeId t, Id id, const void* data, size_t size, uint64_t step);
    // The step the event an observer hears is tagged with, as Croquet's now() is; elsewhere the board step.
    uint64_t event_step() const { return event_step_ == kNoEventStep ? board_step() : event_step_; }
    static constexpr uint64_t kNoEventStep = ~uint64_t(0);
    // What event_step() names while code outside dispatch delivers one event (the code process); kNoEventStep clears it.
    void set_event_step(uint64_t step) { event_step_ = step; }

    // How many threads run systems, the step's own among them: one, as on an iPad, until a machine gives more. Each other one is woken for that many seconds of work.
    void set_threads(uint32_t threads, double worth_waking = kWorthWaking);

    // Runs the four phases; what a system changes in Publish goes out with the next step.
    void step();
    // Runs one system now, alone in this world: agents' code in its deferred one, where all that its Commands do is queued.
    void run(QuerySystem& system);
    void dispatch() { dispatch_observers(); }
    void collect(Author author);
    void collect_ops(Author author);
    // This step's changes and structural ops so far, pending ones collected first; in Publish the step's final lists.
    std::span<const Change> step_changes();
    std::span<const LoggedOp> step_ops();
    // Has the world keep each step's events for step_events(), which gives none until then.
    void keep_step_events() { keeps_step_events_ = true; }
    // f(const RaisedEvent&) for each event heard since the last Publish, in the order they were raised.
    template <class F> void step_events(F&& f) const { each_event(heard_, f); }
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
    friend class AsyncSystems;
    friend class Copy;
    friend struct HeardRow;

    struct System {
        std::string name;
        Author author;
        HowOften how_often;
        Phase phase = Phase::Systems;
        // Among agents' code, which comes after DaVinci's own.
        bool agents = false;
        // DaVinci's own, in its library; stopped, it keeps its place and doesn't run.
        bool own = false;
        bool stopped = false;
        // How often DaVinci runs it, whatever an agent set.
        HowOften installed;
        bool enabled = true;
        bool crashed = false;
        // Its own code said how often to run while it ran, so this run doesn't end it.
        bool set_again = false;
        // The step it was added, set or last ran in.
        uint64_t since = 0;
        // Shared, so code that replaces itself runs to its end.
        std::shared_ptr<const SystemFn> code;
        Id entity;
        // Its code, if it takes queries; the seconds that took when it was last timed, and the step from which it is timed again.
        std::shared_ptr<QuerySystem> queries;
        double took = 0;
        uint64_t timed_next = 0;
        // An asynchronous system has this instead of code that a step runs.
        std::shared_ptr<const AsyncStart> start;
    };
    // What the asynchronous systems have a step do (async_systems.cpp).
    struct BesideSteps {
        virtual ~BesideSteps() = default;
        virtual void before_step() = 0;
        virtual void after_step() = 0;
        virtual void describe(const System& s, SystemInfo& info) const = 0;
        virtual AsyncStart on_thread(SystemFn fn) const = 0;
    };
    using SystemList = std::vector<std::shared_ptr<System>>;
    // Systems that take queries and follow each other: each starts when those it needs are done, and the next group when all of this one are.
    struct Group {
        std::vector<System*> systems;
        // As planned, also for a system that gets other code while the group runs.
        std::vector<std::shared_ptr<QuerySystem>> code;
        Needs needs;
        bool takes(const System& next) const;
    };
    // The systems that take queries, from one place in the list to the next system that takes the World.
    struct Stretch {
        size_t first = 0, end = 0;
        std::vector<Group> groups;
    };
    // Those met so far; for another list or other code they are made anew.
    struct Plan {
        std::shared_ptr<const SystemList> systems;
        uint64_t code_version = 0;
        std::vector<Stretch> stretches;
    };
    struct Observer {
        std::string name;
        ObserverFn fn;
        ObserverSettings settings;
        Hears hears;
        TypeId type;
        // The first structural op it hears of, counted from the world's first.
        uint64_t from;
        // One of DaVinci's own that hears nothing until it is started again.
        bool stopped = false;
        // Removed: it hears nothing more, and goes at the end of the step.
        bool ended = false;
    };
    using ObserverList = std::vector<std::unique_ptr<Observer>>;
    using ObserversByType = std::unordered_map<TypeId, ObserverList>;
    enum class CmdKind : uint8_t { Create, Destroy, Set, Remove, Parent, Copy, Twin, Reshape };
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

    // Room for its bytes.
    DV_INLINE std::byte* add_event(const EventHdr& h) {
        const size_t at = events_.size(), n = sizeof(EventHdr) + align_up(h.size, 8);
        if (DV_UNLIKELY(events_.capacity() - at < n)) events_.reserve(std::max(at + n, 2 * events_.capacity()));
        events_.resize(at + n);
        std::memcpy(events_.data() + at, &h, sizeof(h));
        return events_.data() + at + sizeof(h);
    }
    TypeId resolve(uint32_t key, TypeDesc (*describe_fn)());
    void remember(uint32_t key, TypeDesc (*describe_fn)(), TypeId t);
    TypeId placeholder(uint32_t key) const { return kUnboundBase + key; }
    // The store's number of a list of C++ types; 0 before an entity was made with them at once, and while none can be.
    uint32_t known_list(uint32_t key) const { return deferred_ || iterating_ || key >= list_cache_.size() ? 0 : list_cache_[key]; }
    Id create_raw(Id parent, std::span<const ComponentValue> values, uint32_t list_key);
    void forget_lists();
    bool dead(TypeId t) const { return t < s_->types.n && (s_->types[t].flags & kTypeDead); }
    // The board's type for this layout, else a placeholder whose registration is queued.
    TypeId bound_or_queued(const TypeDesc& d, uint32_t key);
    TypeId queue_type(const TypeDesc& d, uint32_t key);
    const TypeDesc* queued_type(TypeId t) const;
    // A type this world has met, as its C++ describes it.
    TypeDesc described(TypeId t) const;
    // A value's size for a type this world can write: bound, or queued by this deferred world.
    bool sized(TypeId t, uint32_t& size) const;
    // Whether each component has a value, of a type this world can write; if not, one made later has them set one by one.
    bool all_given(std::span<const ComponentValue> values) const;
    StructChange& queue(StructChange::Kind kind, Id id, Id parent = {}, TypeId type = kNoType);
    bool set_in_turn(Handle h, Store::Seat seat, TypeId t, const void* value, uint32_t size);
    void create_later(Id id, Id parent, std::span<const ComponentValue> values);
    Id copy_later(Id source, Id parent, Id root, bool twin = false);
    void move_observers(TypeId from, TypeId to);
    bool reshape(TypeId from, TypeId to, const std::vector<std::byte>& defaults);
    void apply_commands();
    // Whether systems are the board's to change, which hears of it with the rest of a turn or a push.
    bool asks() const { return deferred_ || copy_; }
    // Nobody is asked about no machine: that is told where it is called.
    bool asks(Machine machine) const { return asks() && machine.id; }
    // Whether an observer is the board's to remove: a copy's own are those of events.
    bool asks_to_remove(const std::string& observer) const { return deferred_ || (copy_ && !has_observer(observer)); }
    SystemAsk& ask(SystemAsk::Kind kind, const std::string& name);
    void ask_add(std::string name, PlainCode code, HowOften how_often, Place place, Id entity = {});
    void ask_observe(Hears what, TypeId t, const std::string& name, PlainCode code, const ObserverSettings& settings);
    // The same for the tree of another machine: what a turn that crashed asked is never done.
    SystemAsk& ask(Machine machine, SystemAsk::Kind kind, const std::string& name);
    // With an agent's code; null, with a report, in a world that has nobody to ask.
    SystemAsk* ask_for(Machine machine, SystemAsk::Kind kind, const std::string& name, PlainCode code);
    // The one that has the name in the step, and DaVinci's own by that name, running or not.
    SystemList::const_iterator find_system(const std::string& name) const;
    SystemList::const_iterator find_own(const std::string& name) const;
    void add_system(SystemList::const_iterator at, System s);
    void insert(SystemList::const_iterator at, System s);
    void add_last(System s);
    void add_beside(const Place& place, System s);
    static System own_system(std::string name, HowOften how_often, Author author, Phase phase = Phase::Systems);
    static System with_code(System s, SystemCode fn);
    // New code for one that is there; an asynchronous one stays that.
    void set_code(System& s, SystemCode fn);
    // An agent's from now on; of one of DaVinci's own the library keeps a copy, stopped.
    System& hand_over(SystemList::const_iterator at, Author author);
    template <class W, class F> static void each_observer(W& w, F&& f) {
        for (auto& by_type : w.observers_)
            for (auto& [t, list] : by_type)
                for (auto& o : list)
                    if (!o->ended) f(*o);
    }
    void drop_system(System& s);
    System& system_named(const std::string& name) const;
    void run_phase(Phase phase);
    // Whether its time has come, at this many steps a second, which are looked up when they are first needed.
    bool due(const System& s, double& rate);
    // Whether nothing keeps it from running; one whose entity is gone goes.
    bool may_run(System& s) {
        if (s.crashed || !author_enabled(s.author.agent)) return false;
        if (!s.entity || s_->alive(s.entity)) return true;
        drop_system(s);
        return false;
    }
    void run_one(System& s);
    // It ran: it counts from now, or goes if it runs once.
    void has_run(System& s) {
        s.since = step_number();
        if (s.how_often.seconds > 0) ++systems_version_;
        if (s.how_often.once) drop_system(s);
    }
    // Runs the systems from there to the next one that takes the World, and gives that one's place.
    size_t run_stretch(const std::shared_ptr<const SystemList>& systems, size_t first, double& rate);
    Stretch& planned(const std::shared_ptr<const SystemList>& systems, size_t first);
    // Those of it that are in running_.
    void run_group(const Group& group);
    void run_beside(const Group& group);
    double longest_chain(const Group& group) const;
    void share(const Needs& needs, uint32_t more, const std::function<void(size_t)>& run);
    // How many other threads are worth waking for that many seconds of work in so many pieces.
    uint32_t helpers(double seconds, size_t pieces) const;
    Threads& threads();
    // Calls f(from, to) for runs of rows that together are all of them, on several threads if that pays.
    void split(size_t rows, Commands* commands, const std::function<void(size_t, size_t)>& f);
    // The marks of what one system wrote, as its author's changes.
    void collect_writes(Author by, const SystemAccess& access);
    void write_as(Author author);
    void dispatch_observers();
    void keep_for_publish(PackedEvents& heard);
    // Calls f(const RaisedEvent&) for each packed event.
    template <class F> static void each_event(const PackedEvents& packed, F&& f) {
        for (size_t at = 0; at < packed.size();) {
            EventHdr h;
            std::memcpy(&h, packed.data() + at, sizeof(h));
            const std::byte* bytes = packed.data() + at + sizeof(h);
            at += sizeof(h) + align_up(h.size, 8);
            f(RaisedEvent{h.type, h.id, h.step, {bytes, h.size}});
        }
    }
    // What hearing of a type's changes or removals takes, from its first observer on.
    void prepare(Hears what, TypeId t);
    void hear_existing();
    void hear_structure(size_t end);
    void hear_changes(size_t end);
    void hear_events();
    void tell(Observer& o, HeardRow& row);
    void tell(ObserverList& list, HeardRow& row, uint64_t op = ~uint64_t(0));
    void tell(Hears what, TypeId t, Id id, const void* value, uint64_t op);
    void tell_added(TypeId t, Id id, uint64_t op);
    void tell_removed(TypeId t, Id id, uint64_t op);
    // Before the store's log is drained, which their ops are in.
    void take_last_values();
    // What a component held when this op removed it; null if nobody listened then. Asked for in the ops' order.
    const std::byte* last_value(TypeId t, uint64_t op);
    // The number the next structural op gets.
    uint64_t next_op() const { return ops_before_ + ops_.size(); }
    // Lets go of what ended or whose entity is gone.
    void tidy();
    // Where agents' code keeps what it is handed to write; none in the process that owns the store.
    Kept* kept() { return deferred_ ? &kept_ : nullptr; }

    Store* s_;
    Arena* owned_arena_ = nullptr;
    std::unique_ptr<Payloads> payloads_;
    // Of a board with asynchronous systems; of the copy one of them works on.
    std::unique_ptr<BesideSteps> beside_;
    Copy* copy_ = nullptr;
    TypeId t_parent_gone_ = kNoType;
    // By a C++ type's number, its type here, kNoType until first met; never resized.
    std::vector<TypeId> type_cache_ = std::vector<TypeId>(detail::kMaxTypeKeys, kNoType);
    std::vector<TypeDesc (*)()> describers_;
    std::vector<uint32_t> list_cache_;
    uint64_t board_step_ = 0, live_step_ = 0;
    std::atomic<uint64_t> durable_{~uint64_t(0)};
    bool durable_needed_ = false;
    std::mutex session_m_;
    std::condition_variable session_cv_;
    uint64_t session_step_ = ~uint64_t(0);
    // Replaced when a system comes or goes, never changed, so a running phase goes on with the list it began with.
    std::shared_ptr<const SystemList> systems_ = std::make_shared<SystemList>();
    uint64_t systems_version_ = 0;
    // Goes up when a system gets new code or a C++ type another number.
    uint64_t code_version_ = 0;
    Plan plan_;
    // Of the group that runs, null for one that isn't due.
    std::vector<System*> running_;
    uint32_t most_threads_ = 1;
    double worth_waking_ = kWorthWaking;
    std::unique_ptr<Threads> threads_;
    // While the systems of a group run, nothing of the world itself changes.
    bool together_ = false;
    // The types they looked up meanwhile, by name, so that new ones get the same numbers on every run.
    std::mutex asked_m_;
    std::map<std::string, std::pair<uint32_t, TypeDesc (*)()>> asked_;
    std::vector<uint16_t> authors_off_;
    Mirrored mirrored_;
    std::vector<SystemAsk> asks_;
    std::vector<std::string> stopped_systems_, stopped_observers_;
    bool still_due_ = false;
    bool runs_once_ = false;
    // When the last step began, in seconds.
    std::optional<double> stepped_at_;
    // The last frame that gave its time, and the step it was drawn in.
    std::optional<std::pair<uint64_t, double>> shown_;
    double usual_step_ = 0;
    // By what they hear.
    std::array<ObserversByType, 4> observers_;
    // Those yet to be told what is already there.
    std::vector<Observer*> waiting_;
    // For each type some observer hears the changes of.
    std::unordered_map<TypeId, Told> told_;
    // What the components held that this step's ops removed, in the ops' order; the bytes stay where they are.
    struct Last {
        uint64_t op;
        TypeId type;
        const std::byte* value;
    };
    std::vector<Last> last_values_;
    std::vector<std::vector<std::byte>> last_bytes_;
    size_t seen_last_ = 0;
    bool to_tidy_ = false;
    std::vector<Cmd> cmds_;
    std::vector<std::byte> cmd_data_;
    bool deferred_ = false;
    // Also a value for a component that is there, as others may be reading it.
    bool queues_all_ = false;
    Kept kept_{s_};
    std::vector<StructChange> structure_;
    // The components that structure_ removes.
    std::set<std::pair<uint64_t, TypeId>> removed_;
    // Each queued type's placeholder and its Register in structure_.
    std::vector<std::pair<TypeId, size_t>> queued_types_;
    std::vector<std::vector<std::byte>> reshape_defaults_;
    PackedEvents events_, events_work_, heard_;
    // The type of the last event raised, and whether it names payloads.
    TypeId raised_type_ = kNoType;
    bool raised_names_ = false;
    uint64_t event_step_ = kNoEventStep;
    std::vector<Change> changes_, published_changes_;
    std::vector<LoggedOp> ops_, published_ops_;
    size_t seen_changes_ = 0, seen_ops_ = 0;
    // Structural ops of the steps before this one.
    uint64_t ops_before_ = 0;
    bool publishing_ = false;
    bool keeps_step_events_ = false;
    int iterating_ = 0;
    bool follows_registry_ = false;
    Author author_;
};

// One of DaVinci's own systems in Receive, Observers or Publish, at its fixed place there whatever is opened first.
void library_system(World& w, const std::string& name, World::SystemFn fn);

template <class T> TypeDesc describe_default() {
    return describe<T>({}, ComponentTraits<T>::storage);
}

// An entity's components and their values as text; empty for one without any.
std::string describe(World& w, Id id);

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
template <class T> Mut<T> World::try_write(Handle h) {
    const TypeId t = type<T>();
    if (t >= s_->meta.n) return {};
    // First, with a lookup of its own: beside the one below it slowed DaVinci's own writes.
    if (DV_UNLIKELY(deferred_)) kept_.value(h, t);
    const Store::Seat seat = s_->seat_of(h);
    const uint32_t place = *seat.place;
    if (std::byte* v = s_->placed(place, t, detail::kStoredSize<T>)) return Mut<T>(reinterpret_cast<T*>(v), s_, t, place >> kBlockShift, place & kRowMask);
    Pool* p = s_->meta[t].pool >= 0 ? &s_->pools[size_t(s_->meta[t].pool)] : nullptr;
    const int32_t at = p ? s_->pool_index_at(*p, seat.slot) : -1;
    if (at < 0) return {};
    return Mut<T>(reinterpret_cast<T*>(s_->pool_at(*p, uint32_t(at))), s_, *p, uint32_t(at));
}

template <class T> Mut<T> World::write(Handle h) {
    const Mut<T> value = try_write<T>(h);
    DV_CHECK(value, "write: entity has no %s", type<T>() < s_->meta.n ? s_->type(type<T>()).name.p : "unbound type");
    return value;
}

template <class T> Id World::single() {
    Query<const T> all = query<const T>();
    Id found;
    if (all.count() == 1) all.each([&](Id id, const T&) { found = id; });
    return found;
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

// What the call for one event changed can end the row: the rest is then told event by event as it is now.
DV_INLINE bool HeardRow::advance(World& w) {
    w.flush();
    if (next == end || w.systems_version_ != systems_version || !(w.author_ == author)) return false;
    World::EventHdr h;
    std::memcpy(&h, next, sizeof(h));
    if (h.type != type) return false;
    id = h.id;
    value = next + sizeof(h);
    next += sizeof(h) + align_up(h.size, 8);
    w.event_step_ = h.step;
    return true;
}

inline QueryBase::Iterating::Iterating(World* world) : w(world) {
    if (w) ++w->iterating_;
}

inline QueryBase::Iterating::~Iterating() {
    if (w && --w->iterating_ == 0) w->flush();
}

template <class... Ts> template <class F> void Query<Ts...>::with_columns(uint32_t table, F&& f) {
    Store& s = *w_->s_;
    const Table& tb = s.tables[table];
    const int16_t* at = s.col_index + size_t(table) * s.stride;
    [&]<size_t... I>(std::index_sequence<I...>) {
        f(detail::TableColumn<Ts>(s, tb, uint32_t(at[ids_[I]]))...);
    }(std::index_sequence_for<Ts...>{});
}

// Finds each table's columns once, before its first row, so the loops below look nothing up.
template <class... Ts> template <class F> void Query<Ts...>::each_table(F&& f) {
    refresh();
    Store& s = *w_->s_;
    const Iterating loop(taken_ ? nullptr : w_);
    for (uint32_t ti : matched_) {
        Table& tb = s.tables[ti];
        if (!tb.rows) continue;
        const int16_t* at = s.col_index + size_t(ti) * s.stride;
        [&]<size_t... I>(std::index_sequence<I...>) {
            f(tb, tb.rows, detail::TableColumn<Ts>(s, tb, uint32_t(at[ids_[I]]))...);
        }(std::index_sequence_for<Ts...>{});
    }
}

template <class... Ts> void Query<Ts...>::keep() {
    if constexpr ((detail::kWrites<Ts> || ...)) {
        static constexpr std::array<bool, N> written{detail::kWrites<Ts>...};
        if (Kept* kept = w_->kept()) keep_matches(*kept, ids_.data(), written.data(), N);
    }
}

template <class... Ts> template <class F> void Query<Ts...>::each(F&& f) {
    keep();
    if (!tables_only()) return run_sparse<false>(f);
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        uint32_t reached = 0;
        const detail::AtEnd marks([&] { (cols.mark(reached), ...); });
        while (reached < rows) {
            const uint32_t row = reached++;
            f(Handle(ids[row]), cols.at(row)...);
        }
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_tracked(F&& f) {
    if (!tables_only()) return run_sparse<true>(f);
    Kept* const kept = w_->kept();
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        each_block(tb, rows, [&](uint32_t first, uint32_t place, uint32_t n) {
            const uint32_t block = place >> kBlockShift;
            for (uint32_t row = 0; row < n; ++row) f(Handle(ids[first + row]), cols.tracked(first, block, row, kept)...);
        });
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_chunk(F&& f) {
    DV_CHECK(tables_only(), "each_chunk: every component must be stored in tables");
    keep();
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const detail::AtEnd marks([&] { (cols.mark(rows), ...); });
        f(size_t(rows), static_cast<const Id*>(tb.ids), cols.values...);
    });
}

// Marked here at the end, so no two threads mark the same word.
template <class... Ts> template <class F> void Query<Ts...>::par_each(F&& f) {
    if (!tables_only() || w_->deferred()) return each(f);
    refresh();
    // The first row of each matching table, in all of their rows.
    std::vector<size_t> first;
    size_t rows = 0;
    for (uint32_t ti : matched_) {
        first.push_back(rows);
        rows += w_->s_->tables[ti].rows;
    }
    const Iterating loop(taken_ ? nullptr : w_);
    const detail::AtEnd marks([&] {
        for (uint32_t ti : matched_) with_columns(ti, [&](detail::TableColumn<Ts>... cols) { (cols.mark(cols.table->rows), ...); });
    });
    w_->split(rows, commands_, [&](size_t from, size_t to) {
        for (size_t k = size_t(std::upper_bound(first.begin(), first.end(), from) - first.begin()) - 1; from < to; ++k) {
            const Table& tb = w_->s_->tables[matched_[k]];
            const uint32_t row = uint32_t(from - first[k]), end = uint32_t(std::min(size_t(tb.rows), row + (to - from)));
            with_columns(matched_[k], [&](detail::TableColumn<Ts>... cols) {
                const Id* ids = tb.ids;
                for (uint32_t r = row; r < end; ++r) f(Handle(ids[r]), cols.at(r)...);
            });
            from += end - row;
        }
    });
}

// A sparse component or exclusion is looked up for every entity.
template <class... Ts> template <bool Tracked, class F> void Query<Ts...>::run_sparse(F&& f) {
    refresh();
    Store& s = *w_->s_;
    const Iterating loop(taken_ ? nullptr : w_);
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
                    else return sparse_[K] ? Mut<T>(value, &s, *pools[K], at[K], kept) : Mut<T>(value, &s, ids_[K], block, at[K], kept);
                };
                f(e, arg(std::integral_constant<size_t, I>{})...);
            } else {
                auto mark = [&]<class T>(size_t k) __attribute__((always_inline)) {
                    if constexpr (detail::kWrites<T>) {
                        if (sparse_[k]) s.mark_member(*pools[k], at[k]);
                        else s.mark_row(block, at[k], ids_[k]);
                    }
                };
                const detail::AtEnd marks([&]() __attribute__((always_inline)) { (mark.template operator()<Ts>(I), ...); });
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

template <class T, class... Ts> Id Commands::create(Id parent, const T& first, const Ts&... rest) {
    static_assert(detail::kAllDifferent<T, Ts...>, "create: each component once");
    const Id id = new_id();
    const auto run = [](World& w, const Command& c, const std::byte* at) {
        const auto next = [&]<class C>(std::type_identity<C>) { return ComponentValue{w.type<C>(), std::exchange(at, at + kRoom<C>)}; };
        const ComponentValue values[] = {next(std::type_identity<T>{}), next(std::type_identity<Ts>{})...};
        w.create_with_id(c.id, c.other, values);
    };
    write_down({run, id, parent}, first, rest...);
    return id;
}

template <class T> void Commands::set(Id id, const T& value) {
    write_down({[](World& w, const Command& c, const std::byte* v) { w.set_raw(c.id, w.type<T>(), v); }, id}, value);
}

template <class T> void Commands::remove(Id id) {
    write_down({[](World& w, const Command& c, const std::byte*) { w.remove<T>(c.id); }, id});
}

template <class E> void Commands::send(Id target, const E& event) {
    write_down({[](World& w, const Command& c, const std::byte* v) { w.send_raw(c.id, w.type<E>(), v, sizeof(E)); }, target}, event);
}

template <class... Ts> void Commands::write_down(Command c, const Ts&... values) {
    [[maybe_unused]] std::byte* at = room(c, (kRoom<Ts> + ... + 0));
    ((std::memcpy(at, &values, sizeof(Ts)), at += kRoom<Ts>), ...);
}

namespace detail {
template <class F, class... Ps> class QuerySystemOf final : public QuerySystem {
public:
    explicit QuerySystemOf(const F& fn) : fn_(fn) {}
    void run() override {
        std::apply([&](auto&... held) { fn_(give(held)...); }, *held_);
    }

private:
    static constexpr bool kCommands = (std::is_same_v<Ps, Commands&> || ...);
    // In the order it takes them, so that every run gives new types the same numbers.
    void take([[maybe_unused]] World& w) override { held_.emplace(Held{hold(w, std::type_identity<Ps>{})...}); }

    template <class... Ts> Query<Ts...> hold(World& w, std::type_identity<Query<Ts...>>) {
        Query<Ts...> q = w.query<Ts...>();
        q.taken_ = true;
        if (kCommands) q.commands_ = &commands_;
        ((kWrites<Ts> ? access_.writes : access_.reads).push_back(w.type<std::remove_const_t<Ts>>()), ...);
        return q;
    }
    Commands* hold(World&, std::type_identity<Commands&>) {
        access_.commands = true;
        return &commands_;
    }
    // A copy each run, so what the system leaves out of one is left out in that run.
    template <class... Ts> static Query<Ts...> give(Query<Ts...>& q) {
        q.refresh();
        return q;
    }
    static Commands& give(Commands* c) { return *c; }

    using Held = std::tuple<std::conditional_t<std::is_same_v<Ps, Commands&>, Commands*, Ps>...>;
    F fn_;
    std::optional<Held> held_;
};

template <class R, class... Ps> template <class F> std::shared_ptr<QuerySystem> Params<R (*)(Ps...)>::system(const F& fn) {
    return std::make_shared<QuerySystemOf<F, Ps...>>(fn);
}

// Makes a system of the plain function at an address.
template <class By, class... Ps> std::shared_ptr<QuerySystem> query_system(void* at) {
    using Code = void (*)(Ps...);
    return std::make_shared<QuerySystemOf<Code, Ps...>>(reinterpret_cast<Code>(at));
}

template <class R, class... Ps> template <class By, class F> PlainCode Params<R (*)(Ps...)>::plain(const F& fn) {
    PlainCode code = plain_function<Ps...>(fn);
    if (code.at) code.queries = &query_system<By, Ps...>;
    return code;
}
} // namespace detail

} // namespace dv

DV_FIELDS(dv::ParentGone, parent)
DV_LOCAL(dv::ParentGone)
