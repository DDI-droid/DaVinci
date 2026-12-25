#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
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
    Mut(T* p, ChangeMark mark, bool* any) : p_(p), mark_(mark), any_(any) {}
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
        mark_.set();
        *any_ = true;
    }
    T* p_;
    ChangeMark mark_;
    bool* any_;
};

namespace detail {
// The bytes a component takes in the store; a tag takes none.
template <class T> constexpr size_t kStored = [] {
    if constexpr (HasReflect<T>::value) return Reflect<T>::tag ? size_t(0) : sizeof(T);
    else return std::is_empty_v<T> ? size_t(0) : sizeof(T);
}();

// Writes, then marks what was written, also when a write throws.
template <class Writes, class Mark> DV_INLINE void write_and_mark(Writes&& writes, Mark&& mark) {
    try {
        writes();
    } catch (...) {
        mark();
        throw;
    }
    mark();
}

// One component's column in a table, its addresses read once so that a loop over the rows can be inlined and vectorised.
template <class T> struct TableColumn {
    // Every row of a tag is the same place.
    static constexpr bool kTag = kStored<std::remove_const_t<T>> == 0;

    TableColumn() = default;
    TableColumn(Store& s, const Table& t, uint32_t column)
        : values(reinterpret_cast<T*>(t.cols[column].elem ? t.cols[column].data : s.tag_dummy)), dirty(t.cols[column].dirty), blocks(t.blocks.data),
          changed(s.type_blocks(t.types[column]).changed), any(&s.any_dirty) {}

    DV_INLINE T& at(uint32_t row) const { return values[kTag ? 0 : row]; }
    // The row's value as each_tracked hands it out.
    DV_INLINE decltype(auto) tracked(uint32_t row) const {
        if constexpr (std::is_const_v<T>) return at(row);
        else return Mut<T>(&at(row), mark(row), any);
    }
    DV_INLINE ChangeMark mark(uint32_t row) const {
        uint32_t block = blocks[row >> kRowBits];
        return {dirty, row, changed + block};
    }
    void mark_first(uint32_t rows) const {
        if constexpr (!std::is_const_v<T> && !kTag) {
            dv::mark_first(dirty, rows);
            for (uint32_t k = 0; k * kBlockRows < rows; ++k) changed[blocks[k]] = true;
            *any = true;
        }
    }

    T* values = nullptr;
    MarkWord* dirty = nullptr;
    const uint32_t* blocks = nullptr;
    bool* changed = nullptr;
    bool* any = nullptr;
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
constexpr uint32_t kMaxTypeNumbers = 1u << 16;
uint32_t next_type_number();
// A C++ type's number in this process, given before main runs or, in code compiled later, before that code runs.
template <class T> inline const uint32_t type_number = next_type_number();
} // namespace detail

// Events one after another, each its element and its bytes padded to 8. Room is only written by the event that takes it.
class EventList {
public:
    // Events of one type and step that follow each other, `stride` bytes apart, from byte `at` on.
    struct Row {
        TypeId type;
        uint32_t size;
        uint64_t step;
        size_t at;
        size_t stride() const { return sizeof(Id) + align_up(size, 8); }
    };
    // Room for an event's bytes behind its element.
    DV_INLINE std::byte* add(TypeId type, uint32_t size, uint64_t step, Id id) {
        if (DV_UNLIKELY(type != last_.type || size != last_.size || step != last_.step)) start_row(type, size, step);
        const size_t n = last_.stride();
        if (DV_UNLIKELY(size_ + n > room_)) grow(size_ + n);
        std::byte* at = data_.get() + size_;
        size_ += n;
        std::memcpy(at, &id, sizeof(id));
        return at + sizeof(id);
    }
    // f(row, where it starts, where it ends).
    template <class F> void each_row(F&& f) const {
        for (size_t i = 0; i < rows_.size(); ++i) f(rows_[i], data_.get() + rows_[i].at, data_.get() + (i + 1 < rows_.size() ? rows_[i + 1].at : size_));
    }
    bool empty() const { return !size_; }
    void clear() {
        size_ = 0;
        rows_.clear();
        last_ = kNone;
    }

private:
    static constexpr Row kNone{kNoType, 0, 0, 0};
    DV_NOINLINE void start_row(TypeId type, uint32_t size, uint64_t step) { rows_.push_back(last_ = {type, size, step, size_}); }
    void grow(size_t need) {
        size_t room = std::max(need, room_ * 2);
        auto bigger = std::make_unique_for_overwrite<std::byte[]>(room);
        if (size_) std::memcpy(bigger.get(), data_.get(), size_);
        data_ = std::move(bigger);
        room_ = room;
    }
    std::unique_ptr<std::byte[]> data_;
    size_t size_ = 0, room_ = 0;
    std::vector<Row> rows_;
    Row last_ = kNone;
};

// The component types a query asks for or rules out; kept in the query, so making one takes no memory from the heap.
struct TypeList {
    static constexpr size_t kMost = 16;
    void push_back(TypeId t) {
        DV_CHECK(n < kMost, "query: more than %zu components", kMost);
        types[n++] = t;
    }
    const TypeId* begin() const { return types; }
    const TypeId* end() const { return types + n; }
    bool empty() const { return !n; }
    TypeId types[kMost] = {};
    uint32_t n = 0;
};

class QueryBase {
public:
    size_t count();

protected:
    explicit QueryBase(World* w) : w_(w) {}
    void refresh();
    bool matches(uint32_t table) const;
    // While it stands, structural changes wait; they are applied when the outermost iteration ends, even if a visit throws.
    struct Iterating {
        World* w;
        explicit Iterating(World* w);
        ~Iterating();
    };

    World* w_;
    TypeList table_req_, sparse_req_, table_excl_, sparse_excl_;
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
    Query(World* w, std::array<TypeId, N> ids);
    bool tables_only() const { return sparse_req_.empty() && sparse_excl_.empty(); }
    // Whether its one component is sparse and it excludes nothing.
    bool one_pool() const { return sparse_[0] && sparse_excl_.empty() && table_excl_.empty(); }
    template <bool Tracked, class F> void each_member(F&& f);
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

    template <class T> DV_INLINE TypeId type();
    template <class T> TypeId component(Storage storage, uint32_t flags = 0);
    TypeId component(const TypeDesc& d);
    // An iPad's world takes every type from the board's registry instead of registering its own.
    void follow_registry(bool on) { follows_registry_ = on; }
    bool follows_registry() const { return follows_registry_; }
    // Forgets cached type numbers, after the registry is replaced.

    // Types this world could not bind are looked up again after the registry grows; their observers move with them.
    void rebind_types();
    // Converts the values of an older layout to a newer one by field name; false if any cannot convert.
    bool convert_values(TypeId from, TypeId to);

    Id create(Id parent = {});
    // A new element with these components: create() and a set() for each, written once and in their place.
    template <class T, class... Ts> Id create(Id parent, const T& first, const Ts&... rest);
    // As create(), with an id reserved elsewhere; false if the id is taken.
    bool create_with_id(Id id, Id parent = {});

    // Deferred, as agent code's world is: reads and value writes in place, structural changes queued for the owner.
    void set_deferred(bool on);
    bool deferred() const { return deferred_; }
    // The queued changes, leaving none.
    std::vector<StructChange> take_structure();
    bool destroy(Handle h);
    bool alive(Handle h) const { return s_->alive(h); }
    template <class T> bool set(Handle h, const T& v) { return set_raw(h, type<T>(), &v); }
    template <class T> bool add(Handle h) { return set_raw(h, type<T>(), nullptr); }
    template <class T> bool remove(Handle h) { return remove_raw(h, type<T>()); }
    template <class T> bool has(Handle h) { return s_->has(h, type<T>()); }
    // Null when the element has no T. It registers nothing: no element has a type the board doesn't know.
    template <class T> DV_INLINE const T* get(Handle h);
    template <class T> std::optional<T> read(Handle h) {
        const T* p = get<T>(h);
        return p ? std::optional<T>(*p) : std::nullopt;
    }
    template <class T> DV_INLINE Mut<T> write(Handle h);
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
    template <class E, class F> void on(F&& fn, Author author = {}) { on<E>(std::string(), std::forward<F>(fn), author); }
    // A named observer, which code can remove (and so replace) by name.
    template <class E, class F> void on(const std::string& name, F&& fn, Author author = {}) {
        hear(type<E>(), name, [fn = std::forward<F>(fn)](World& w, Id id, const void* e) { fn(w, id, *static_cast<const E*>(e)); }, author);
    }
    // A named observer of events of type t, for code that knows the type only by its number (the board's agent code).
    void on_raw(TypeId t, std::string name, ObserverFn fn, Author author = {}) { hear(t, std::move(name), std::move(fn), author); }
    void remove_observer(const std::string& name);
    bool has_observer(const std::string& name) const;
    template <class E> void emit(Id id, const E& e) { std::memcpy(events_.add(type<E>(), sizeof(E), board_step(), id), &e, sizeof(E)); }
    // f(World&, Id) when an element gains or loses T; f(World&, Id, const T&) when T changes.
    template <class T, class F> void on_add(F&& fn, Author author = {}) {
        observe(on_add_, type<T>(), [fn = std::forward<F>(fn)](World& w, Id id, const void*) { fn(w, id); }, author);
    }
    template <class T, class F> void on_add(const std::string& name, F&& fn, Author author = {}) {
        observe(on_add_, type<T>(), [fn = std::forward<F>(fn)](World& w, Id id, const void*) { fn(w, id); }, author, name);
    }
    template <class T, class F> void on_remove(F&& fn, Author author = {}) {
        observe(on_remove_, type<T>(), [fn = std::forward<F>(fn)](World& w, Id id, const void*) { fn(w, id); }, author);
    }
    template <class T, class F> void on_set(F&& fn, Author author = {}) {
        observe(on_set_, type<T>(), [fn = std::forward<F>(fn)](World& w, Id id, const void* d) { fn(w, id, *static_cast<const T*>(d)); }, author);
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
    void set_author(Author a) {
        author_ = a;
        ++turns_;
    }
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
    // One removed while observers run keeps its function until they are done, as it may be the one running.
    // Hears the events from `at` to `end`, `stride` bytes apart. It returns where it stopped: at `end`, or behind an event during
    // which observers came or went, or the author changed.
    using EventsFn = std::function<const std::byte*(World&, const std::byte* at, const std::byte* end, size_t stride)>;
    // One of events has `events`, any other `fn`.
    struct Observer {
        ObserverFn fn;
        EventsFn events;
        Author author;
        std::string name;
        bool removed = false;
    };
    // Observers stay where they are as others join, so a running one never moves.
    using Observers = std::vector<std::unique_ptr<Observer>>;
    using ObserverMap = std::unordered_map<TypeId, Observers>;
    enum class CmdKind : uint8_t { Create, Destroy, Set, Remove, Parent, Copy, Reshape };
    struct Cmd {
        CmdKind kind;
        TypeId type;
        Id id, other, extra;
        uint32_t off, size;
        bool has_value;
    };

    // As get() while this world hasn't met the type; pure, since all it notes is the type's number on the board.
    [[gnu::pure, gnu::cold, gnu::noinline]] const void* get_first(Id id, uint32_t key, TypeDesc (*describe_fn)()) const;
    // As write() for a sparse component, or for a type this world hasn't met.
    template <class T> [[gnu::pure, gnu::noinline]] Mut<T> write_first(Handle h) const;
    template <class T> DV_INLINE Mut<T> written(std::byte* v, TypeId t, uint32_t place) const;
    [[noreturn]] void no_component(TypeId t) const;
    // The board's type for a C++ type, or kNoType when the board has none of that name and layout.
    TypeId meet(uint32_t key, TypeDesc (*describe_fn)()) const;
    TypeId resolve(uint32_t key, TypeDesc (*describe_fn)());
    TypeId remember(uint32_t key, TypeDesc (*describe_fn)(), TypeId t) const;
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
    void observe(ObserverMap& map, TypeId t, ObserverFn fn, Author author, std::string name = {}) {
        map[t].push_back(std::make_unique<Observer>(Observer{std::move(fn), {}, author, std::move(name)}));
    }
    // f(World&, Id, const void*) for each event of type t.
    template <class F> void hear(TypeId t, std::string name, F&& f, Author author) {
        EventsFn events = [f = std::forward<F>(f)](World& w, const std::byte* at, const std::byte* end, size_t stride) { return w.hear_row(at, end, stride, f); };
        on_event_[t].push_back(std::make_unique<Observer>(Observer{{}, std::move(events), author, std::move(name)}));
        ++turns_;
    }
    template <class F> const std::byte* hear_row(const std::byte* at, const std::byte* end, size_t stride, const F& f);
    const std::byte* run_events(Observer& o, const std::byte* at, const std::byte* end, size_t stride);
    void dispatch_events(const EventList& events);
    void run_observers(ObserverMap& map, TypeId t, Id id, const void* data);
    void run(Observer& o, Id id, const void* data) {
        become(o.author);
        o.fn(*this, id, data);
        flush();
    }
    // Changes are collected only when the author differs, so each change keeps its author.
    void become(Author author) {
        if (author == author_) return;
        collect(author_);
        set_author(author);
    }
    void drop_removed();

    Store* s_;
    Arena* owned_arena_ = nullptr;
    std::unique_ptr<Payloads> payloads_;
    TypeId t_parent_gone_ = kNoType;
    // The board's type for each C++ type by its number, kNoType while it has none this world has met.
    mutable std::vector<TypeId> type_ids_ = std::vector<TypeId>(detail::kMaxTypeNumbers, kNoType);
    // The C++ types this world has met, by number: how to describe each, and its type on the board or its placeholder.
    struct Met {
        TypeDesc (*describe)() = nullptr;
        TypeId type = kNoType;
    };
    mutable std::vector<Met> met_;
    uint64_t board_step_ = 0;
    std::atomic<uint64_t> durable_{~uint64_t(0)};
    bool durable_needed_ = false;
    std::mutex session_m_;
    std::condition_variable session_cv_;
    uint64_t session_step_ = ~uint64_t(0);
    std::vector<std::shared_ptr<System>> systems_;
    ObserverMap on_event_, on_add_, on_remove_, on_set_;
    int dispatching_ = 0;
    bool observers_removed_ = false;
    // Rises as observers of events come and go and as the author changes.
    uint32_t turns_ = 0;
    std::vector<Cmd> cmds_;
    std::vector<std::byte> cmd_data_;
    bool deferred_ = false;
    std::vector<StructChange> structure_;
    // Each queued type's placeholder and its Register in structure_.
    std::vector<std::pair<TypeId, size_t>> queued_types_;
    std::vector<std::vector<std::byte>> reshape_defaults_;
    // Events not heard yet, and room for the next ones while those are.
    EventList events_, spare_events_;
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

template <class T> DV_INLINE TypeId World::type() {
    const TypeId t = type_ids_[detail::type_number<T>];
    return DV_LIKELY(t != kNoType) ? t : resolve(detail::type_number<T>, &describe_registered<T>);
}

template <class T> TypeId World::component(Storage storage, uint32_t flags) {
    TypeDesc d = describe<T>({}, storage);
    d.flags |= flags;
    uint32_t key = detail::type_number<T>;
    return remember(key, &describe_registered<T>, deferred_ ? bound_or_queued(d, key) : component(d));
}

template <class T, class... Ts> Id World::create(Id parent, const T& first, const Ts&... rest) {
    const TypeId types[] = {type<T>(), type<Ts>()...};
    bool bound = true;
    for (TypeId t : types) bound &= t < s_->meta.n;
    if (DV_LIKELY(bound && !deferred_ && !iterating_)) {
        const Id id = s_->new_id();
        const uint32_t table = s_->table_of(1 + sizeof...(Ts), [&](uint32_t i) { return types[i]; });
        if (DV_UNLIKELY(s_->full(table))) {
            const ComponentValue values[] = {{type<T>(), &first}, {type<Ts>(), &rest}...};
            s_->create_with(id, parent, values);
            return id;
        }
        const uint32_t place = s_->create_row(id, table, parent);
        const TypeId* t = types;
        auto put = [&]<class V>(const V& value) {
            if (!s_->put_new(place, *t, &value, detail::kStored<V>)) s_->add(id, *t, &value);
            ++t;
        };
        put(first);
        (put(rest), ...);
        return id;
    }
    Id id = create(parent);
    set(id, first);
    (set(id, rest), ...);
    return id;
}

template <class F> const std::byte* World::hear_row(const std::byte* at, const std::byte* end, size_t stride, const F& f) {
    const uint32_t turn = turns_;
    do {
        Id id;
        std::memcpy(&id, at, sizeof(id));
        f(*this, id, at + sizeof(id));
        at += stride;
    } while (at != end && turns_ == turn);
    return at;
}

template <class T> DV_INLINE const T* World::get(Handle h) {
    const TypeId t = type_ids_[detail::type_number<T>];
    const uint32_t place = s_->place_of(h);
    if (std::byte* v = s_->get_placed(place, t, detail::kStored<T>); DV_LIKELY(v != nullptr)) return reinterpret_cast<const T*>(v);
    if (DV_LIKELY(t != kNoType)) return place & kSparseMask ? static_cast<const T*>(s_->get_sparse(h, t)) : nullptr;
    return static_cast<const T*>(get_first(h, detail::type_number<T>, &describe_registered<T>));
}

template <class T> DV_INLINE Mut<T> World::write(Handle h) {
    const TypeId t = type_ids_[detail::type_number<T>];
    const uint32_t place = s_->place_of(h);
    if (std::byte* v = s_->get_placed(place, t, detail::kStored<T>); DV_LIKELY(v != nullptr)) return written<T>(v, t, place);
    return write_first<T>(h);
}

template <class T> DV_INLINE Mut<T> World::written(std::byte* v, TypeId t, uint32_t place) const {
    return Mut<T>(reinterpret_cast<T*>(v), Store::mark_in(s_->type_blocks(t), place >> kBlockShift, place & kRowMask), &s_->any_dirty);
}

template <class T> Mut<T> World::write_first(Handle h) const {
    TypeId t = meet(detail::type_number<T>, &describe_registered<T>);
    if (t >= s_->meta.n) no_component(t);
    uint32_t place = s_->place_of(h);
    if (std::byte* v = s_->get_placed(place, t, detail::kStored<T>)) return written<T>(v, t, place);
    if (s_->meta[t].pool < 0) no_component(t);
    const Pool& p = s_->pools[size_t(s_->meta[t].pool)];
    int32_t at = s_->pool_index(p, h);
    if (at < 0) no_component(t);
    return Mut<T>(reinterpret_cast<T*>(p.data + size_t(at) * p.elem), p.mark(uint32_t(at)), &s_->any_dirty);
}

template <class... Ts> Query<Ts...> World::query() {
    return Query<Ts...>(this, std::array<TypeId, sizeof...(Ts)>{type<std::remove_const_t<Ts>>()...});
}

template <class... Ts> Query<Ts...>::Query(World* w, std::array<TypeId, N> ids) : QueryBase(w), ids_(ids) {
    const Store& s = *w->s_;
    for (size_t i = 0; i < N; ++i) {
        sparse_[i] = ids[i] < s.meta.n && s.meta[ids[i]].pool >= 0;
        (sparse_[i] ? sparse_req_ : table_req_).push_back(ids[i]);
    }
}

template <class... Ts> template <class X> Query<Ts...>& Query<Ts...>::without() {
    TypeId t = w_->type<X>();
    (t < w_->s_->meta.n && w_->s_->meta[t].pool >= 0 ? sparse_excl_ : table_excl_).push_back(t);
    matched_.clear();
    seen_ = 0;
    return *this;
}

inline QueryBase::Iterating::Iterating(World* w) : w(w) { ++w->iterating_; }
inline QueryBase::Iterating::~Iterating() {
    if (--w->iterating_ == 0) w->flush();
}

// Finds each table's columns once, before its first row, so the loops below look nothing up.
template <class... Ts> template <class F> void Query<Ts...>::each_table(F&& f) {
    refresh();
    Store& s = *w_->s_;
    Iterating guard(w_);
    for (uint32_t ti : matched_) {
        Table& tb = s.tables[ti];
        if (!tb.rows) continue;
        const int16_t* at = s.col_index + size_t(ti) * s.stride;
        [&]<size_t... I>(std::index_sequence<I...>) {
            f(tb, tb.rows, detail::TableColumn<Ts>(s, tb, uint32_t(at[ids_[I]]))...);
        }(std::index_sequence_for<Ts...>{});
    }
}

template <class... Ts> template <class F> void Query<Ts...>::each(F&& f) {
    if constexpr (N == 1)
        if (one_pool()) return each_member<false>(f);
    if (!tables_only()) return run_sparse<false>(f);
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        uint32_t row = 0;
        detail::write_and_mark(
            [&] {
                for (; row < rows; ++row) f(Handle(ids[row]), cols.at(row)...);
            },
            [&] { (cols.mark_first(std::min(row + 1, rows)), ...); });
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_tracked(F&& f) {
    if constexpr (N == 1)
        if (one_pool()) return each_member<true>(f);
    if (!tables_only()) return run_sparse<true>(f);
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        const Id* ids = tb.ids;
        for (uint32_t row = 0; row < rows; ++row) f(Handle(ids[row]), cols.tracked(row)...);
    });
}

template <class... Ts> template <class F> void Query<Ts...>::each_chunk(F&& f) {
    DV_CHECK(tables_only(), "each_chunk: every component must be stored in tables");
    each_table([&](const Table& tb, uint32_t rows, detail::TableColumn<Ts>... cols) {
        detail::write_and_mark([&] { f(size_t(rows), static_cast<const Id*>(tb.ids), cols.values...); }, [&] { (cols.mark_first(rows), ...); });
    });
}

// The members of a sparse component stand side by side with their values, so they are walked as a table is.
template <class... Ts> template <bool Tracked, class F> void Query<Ts...>::each_member(F&& f) {
    using T = std::tuple_element_t<0, std::tuple<Ts...>>;
    constexpr bool kTag = detail::TableColumn<T>::kTag, kWrites = !std::is_const_v<T>;
    Iterating guard(w_);
    Store& s = *w_->s_;
    const Pool& p = s.pools[size_t(s.meta[ids_[0]].pool)];
    const Id* owners = p.owner;
    T* values = reinterpret_cast<T*>(kTag ? s.tag_dummy : p.data);
    const uint32_t n = p.count;
    if constexpr (Tracked && kWrites) {
        for (uint32_t i = 0; i < n; ++i) f(Handle(owners[i]), Mut<T>(&values[kTag ? 0 : i], p.mark(i), &s.any_dirty));
    } else {
        uint32_t i = 0;
        detail::write_and_mark(
            [&] {
                for (; i < n; ++i) f(Handle(owners[i]), values[kTag ? 0 : i]);
            },
            [&] {
                if (!kWrites || kTag || !n) return;
                uint32_t written = std::min(i + 1, n);
                mark_first(p.dirty, written);
                std::fill_n(p.changed, (written + kRowMask) >> kRowBits, true);
                s.any_dirty = true;
            });
    }
}

// A sparse component or exclusion is looked up for every entity.
template <class... Ts> template <bool Tracked, class F> void Query<Ts...>::run_sparse(F&& f) {
    refresh();
    Iterating guard(w_);
    Store& s = *w_->s_;
    constexpr std::array<bool, N> writable{!std::is_const_v<Ts>...};
    std::array<Pool*, N> pools{};
    for (size_t k = 0; k < N; ++k)
        if (sparse_[k]) pools[k] = &s.pools[size_t(s.meta[ids_[k]].pool)];
    std::byte* tag = s.tag_dummy;
    using Columns = std::array<detail::TableColumn<std::byte>, N>;
    std::array<size_t, N> size{};

    // Visits one element, unless a sparse requirement or exclusion rules it out.
    auto visit = [&](const Table& tb, const Columns& cols, uint32_t row) {
        Id e = tb.ids[row];
        uint32_t slot = s.seat_of(e).slot;
        for (TypeId t : sparse_excl_)
            if (s.pool_index_at(s.pools[size_t(s.meta[t].pool)], slot) >= 0) return;
        std::array<std::byte*, N> ptr{};
        std::array<int32_t, N> at{};
        for (size_t k = 0; k < N; ++k) {
            if (!sparse_[k]) {
                ptr[k] = cols[k].values + row * size[k];
                continue;
            }
            at[k] = s.pool_index_at(*pools[k], slot);
            if (at[k] < 0) return;
            ptr[k] = pools[k]->elem ? pools[k]->data + size_t(at[k]) * pools[k]->elem : tag;
        }
        auto mark = [&](size_t k) { return sparse_[k] ? pools[k]->mark(uint32_t(at[k])) : cols[k].mark(row); };
        [&]<size_t... I>(std::index_sequence<I...>) {
            if constexpr (Tracked) {
                auto arg = [&]<size_t K>(std::integral_constant<size_t, K>) -> decltype(auto) {
                    using T = std::tuple_element_t<K, std::tuple<Ts...>>;
                    if constexpr (std::is_const_v<T>) return static_cast<const T&>(*reinterpret_cast<T*>(ptr[K]));
                    else return Mut<T>(reinterpret_cast<T*>(ptr[K]), mark(K), &s.any_dirty);
                };
                f(Handle(e), arg(std::integral_constant<size_t, I>{})...);
            } else {
                detail::write_and_mark([&] { f(Handle(e), *reinterpret_cast<Ts*>(ptr[I])...); },
                                       [&] {
                                           for (size_t k = 0; k < N; ++k) {
                                               if (!writable[k] || !s.type_blocks(ids_[k]).size) continue;
                                               mark(k).set();
                                               s.any_dirty = true;
                                           }
                                       });
            }
        }(std::index_sequence_for<Ts...>{});
    };
    auto columns = [&](uint32_t ti) {
        Columns cols;
        const Table& tb = s.tables[ti];
        for (size_t k = 0; k < N; ++k) {
            if (sparse_[k]) continue;
            cols[k] = {s, tb, uint32_t(s.col_index[size_t(ti) * s.stride + ids_[k]])};
            size[k] = s.type_blocks(ids_[k]).size;
        }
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
            const Loc r = *s.loc(smallest->owner[i]);
            if (!matches(r.table)) continue;
            visit(s.tables[r.table], columns(r.table), r.row);
        }
    } else {
        for (uint32_t ti : matched_) {
            const Table& tb = s.tables[ti];
            uint32_t rows = tb.rows;
            if (!rows) continue;
            Columns cols = columns(ti);
            for (uint32_t row = 0; row < rows; ++row) visit(tb, cols, row);
        }
    }
}

} // namespace dv

DV_FIELDS(dv::ParentGone, parent)
DV_LOCAL(dv::ParentGone)
