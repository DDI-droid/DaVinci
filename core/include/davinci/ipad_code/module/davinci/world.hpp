#pragma once
#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "davinci/calls.hpp"
#include "davinci/reflect.hpp"

// The World agents' code is compiled against for an iPad: the calls and names it uses on the main node. What an iPad can't do isn't here.
namespace dv {

enum class Storage : uint8_t { Table, Sparse };
enum TypeFlag : uint32_t { kTypeTag = 1, kTypeNoSync = 2, kTypeNoSave = 4 };
enum class Delivery : uint8_t { Pulled = 0, Pushed = 1, OnRequest = 2 };

template <class T> struct ComponentTraits {
    static constexpr Storage storage = Storage::Table;
    static constexpr uint32_t flags = 0;
};

#define DV_STORED(T, how, what)                      \
    namespace dv {                                   \
    template <> struct ComponentTraits<T> {          \
        static constexpr Storage storage = how;      \
        static constexpr uint32_t flags = what;      \
    };                                               \
    }
#define DV_SPARSE(T) DV_STORED(T, Storage::Sparse, 0)
#define DV_LOCAL(T) DV_STORED(T, Storage::Sparse, kTypeNoSync | kTypeNoSave)
#define DV_SPARSE_LOCAL_SAVED(T) DV_STORED(T, Storage::Sparse, kTypeNoSync)

// How often a system runs: every step unless it says otherwise. Seconds count from when it was added, set or last ran.
struct HowOften {
    bool once = false;
    double seconds = 0;
    constexpr bool operator==(const HowOften&) const = default;
};
constexpr HowOften once() { return {true, 0}; }
constexpr HowOften once_after(double seconds) { return {true, seconds}; }
constexpr HowOften every(double seconds) { return {false, seconds}; }

// An entity as queries and child lists give it: its id.
struct Handle {
    Id id;
    constexpr Handle() = default;
    constexpr Handle(Id i) : id(i) {}
    constexpr operator Id() const { return id; }
};

// The machine whose tree a call is about, by its entity.
struct Machine {
    Id id;
};

// An entity's children, in no fixed order.
class Kids {
public:
    struct It {
        const Id* at;
        Handle operator*() const { return *at; }
        It& operator++() {
            ++at;
            return *this;
        }
        bool operator!=(const It& o) const { return at != o.at; }
    };
    Kids(const Id* ids, size_t n) : ids_(ids), n_(n) {}
    It begin() const { return {ids_}; }
    It end() const { return {ids_ + n_}; }
    bool empty() const { return !n_; }
    size_t size() const { return n_; }

private:
    const Id* ids_;
    size_t n_;
};

// What write() gives: an entity's value, to change through it. One from try_write() is false when there is no value.
template <class T> class Mut {
public:
    explicit Mut(T* value) : value_(value) {}
    T* operator->() const { return value_; }
    T& operator*() const { return *value_; }
    const T& get() const { return *value_; }
    explicit operator bool() const { return value_ != nullptr; }

private:
    T* value_;
};

namespace detail {

#define DV_ANOTHER_SIZE __attribute__((unavailable("long and size_t have another size on an iPad: use int32_t, int64_t, uint32_t or uint64_t")))
template <> constexpr DV_ANOTHER_SIZE Scalar scalar_of<long>() { return Scalar::I32; }
template <> constexpr DV_ANOTHER_SIZE Scalar scalar_of<unsigned long>() { return Scalar::U32; }
#undef DV_ANOTHER_SIZE

template <class T> constexpr bool is_tag() {
    if constexpr (HasReflect<T>::value) return Reflect<T>::tag;
    else return std::is_empty_v<T>;
}
template <class T> inline constexpr bool kWrites = !std::is_const_v<T> && !is_tag<std::remove_const_t<T>>();

// Passes a component's fields on as DV_FIELDS lists them.
struct Fields : FieldSink {
    int (*delivery_of)(const std::string&);
    explicit Fields(int (*delivery)(const std::string&)) : delivery_of(delivery) {}
    void field(const std::string& name, uint32_t offset, uint32_t size, Scalar kind, uint32_t count) override {
        const int delivery = kind == Scalar::Hash128 ? delivery_of(name) : -1;
        calls::field(name.data(), name.size(), offset, size, count, uint32_t(kind), delivery < 0 ? 0 : uint32_t(delivery));
    }
};

template <class T> uint32_t add_type() {
    static_assert(kComponentOk<T>, "components must be trivially copyable, standard layout");
    static_assert(HasReflect<T>::value, "say what a component holds: DV_FIELDS(Name, field, field), or DV_TAG(Name) for one that holds nothing");
    constexpr bool tag = is_tag<T>();
    const std::string_view name = Reflect<T>::name;
    calls::type(name.data(), name.size(), tag ? 0 : sizeof(T), tag ? 1 : alignof(T), ComponentTraits<T>::flags | (tag ? kTypeTag : 0), uint32_t(ComponentTraits<T>::storage));
    Fields fields(&Deliveries<T>::of);
    Reflect<T>::fields(fields, "", 0);
    if constexpr (!tag && std::is_default_constructible_v<T>) {
        const T value{};
        return calls::type_done(&value);
    } else {
        return calls::type_done(nullptr);
    }
}
// Filled as the code loads, so a component that is laid out differently on the iPad is refused before anything runs.
template <class T> inline const uint32_t type_number = add_type<T>();
template <class T> uint32_t type() { return type_number<std::remove_const_t<T>>; }

// What next() fills for a query of N components.
template <size_t N> struct Found {
    const Id* ids;
    uint32_t scattered;
    std::array<void*, N> at;
};

} // namespace detail

// A pointer means nothing on another machine.
template <class T> struct Reflect<T*> {
    static constexpr const char* name = "";
    static constexpr bool tag = false;
    static void fields(FieldSink&, const std::string&, uint32_t) { static_assert(sizeof(T*) == 0, "a component can't hold a pointer: hold the entity's Id"); }
};

template <class... Ts> class Query {
public:
    static constexpr size_t N = sizeof...(Ts);

    template <class X> Query& without() {
        without_.push_back(detail::type<X>());
        return *this;
    }
    size_t count() { return calls::count(types().data(), N, without_.data(), without_.size()); }

    // f(Id, Ts&...). A non-const component counts as changed where the code leaves it different.
    template <class F> void each(F&& f) {
        rows([&](Id id, Ts&... values) { f(Handle(id), values...); });
    }
    // An iPad's systems have one thread.
    template <class F> void par_each(F&& f) { each(f); }
    // f(Id, Mut<T> or const T&...).
    template <class F> void each_tracked(F&& f) {
        rows([&](Id id, Ts&... values) { f(Handle(id), tracked(values)...); });
    }
    // f(n, ids, T*...) for each table, for bulk operations over whole columns.
    template <class F> void each_chunk(F&& f) {
        runs(true, [&]<size_t... I>(uint32_t n, const detail::Found<N>& found, std::index_sequence<I...>) { f(size_t(n), found.ids, static_cast<Ts*>(found.at[I])...); });
    }

private:
    static std::array<uint32_t, N> types() { return {detail::type<Ts>()...}; }
    template <class T> static decltype(auto) tracked(T& value) {
        if constexpr (std::is_const_v<T>) return (value);
        else return Mut<T>(&value);
    }
    template <class F> void runs(bool whole_tables, F&& f) {
        uint32_t written = 0, bit = 1;
        ((written |= detail::kWrites<Ts> ? bit : 0, bit <<= 1), ...);
        const uint32_t loop = calls::query(types().data(), N, written, without_.data(), without_.size(), whole_tables);
        detail::Found<N> found;
        while (const uint32_t n = calls::next(loop, &found, sizeof(found) / sizeof(uint32_t))) f(n, found, std::index_sequence_for<Ts...>{});
    }
    template <class F> void rows(F&& f) {
        const auto in_a_table = [&](uint32_t n, const Id* ids, Ts*... at) {
            for (uint32_t i = 0; i < n; ++i) f(ids[i], at[i]...);
        };
        const auto scattered = [&](uint32_t n, const Id* ids, Ts* const*... at) {
            for (uint32_t i = 0; i < n; ++i) f(ids[i], *at[i]...);
        };
        runs(false, [&]<size_t... I>(uint32_t n, const detail::Found<N>& found, std::index_sequence<I...>) {
            if (found.scattered) scattered(n, found.ids, static_cast<Ts* const*>(found.at[I])...);
            else in_a_table(n, found.ids, static_cast<Ts*>(found.at[I])...);
        });
    }

    std::vector<uint32_t> without_;
};

// Every pointer and reference it gives is good until the turn ends. What the turn creates, deletes, adds and sends is there when it has ended.
class World {
public:
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    Id create(Id parent = {}) { return Id(calls::create(parent.v)); }
    bool destroy(Handle h) { return calls::destroy(h.id.v); }
    bool alive(Handle h) const { return calls::alive(h.id.v); }
    // Under the parent of the one it copies.
    Id copy(Id id) { return Id(calls::twin(id.v)); }
    Id copy(Id id, Id parent) { return Id(calls::copy(id.v, parent.v)); }

    template <class T> bool set(Handle h, const T& v) { return calls::set(h.id.v, detail::type<T>(), detail::is_tag<T>() ? nullptr : &v); }
    template <class T> bool add(Handle h) { return calls::add(h.id.v, detail::type<T>()); }
    template <class T> bool remove(Handle h) { return calls::remove(h.id.v, detail::type<T>()); }
    template <class T> bool has(Handle h) { return calls::has(h.id.v, detail::type<T>()); }
    template <class T> const T* get(Handle h) { return static_cast<const T*>(calls::value(h.id.v, detail::type<T>(), false)); }
    template <class T> std::optional<T> read(Handle h) {
        const T* p = get<T>(h);
        return p ? std::optional<T>(*p) : std::nullopt;
    }
    template <class T> Mut<T> write(Handle h) {
        const Mut<T> value = try_write<T>(h);
        if (!value) calls::missing(detail::type<T>());
        return value;
    }
    // Writes only if the entity and the component are there.
    template <class T> Mut<T> try_write(Handle h) { return Mut<T>(static_cast<T*>(calls::value(h.id.v, detail::type<T>(), true))); }

    Id parent(Handle h) const { return Id(calls::parent(h.id.v)); }
    bool set_parent(Handle h, Handle parent) { return calls::set_parent(h.id.v, parent.id.v); }
    Kids kids(Handle h) const {
        uint32_t n = 0;
        const Id* ids = calls::kids(h.id.v, &n);
        return Kids(ids, n);
    }
    // Last to first, as on the main node.
    template <class F> void children(Handle h, F&& f) const {
        uint32_t n = 0;
        const Id* ids = calls::kids(h.id.v, &n);
        while (n > 0) f(Handle(ids[--n]));
    }

    template <class... Ts> Query<Ts...> query() { return {}; }
    // An event for the entity, heard when this turn has ended.
    template <class E> bool send(Handle target, const E& e) { return calls::send(target.id.v, detail::type<E>(), &e); }
    // For DaVinci's own code; agents' code uses send().
    template <class E> void emit(Id id, const E& e) = delete;

    // For the main node's functions beside the iPad's in one snippet: only they read and change the systems of a machine's tree.
    struct SystemInfo {
        std::string name;
        HowOften how_often;
        bool on = true, author_on = true, crashed = false;
    };
    template <class... Rest> bool system(Machine, Rest&&...) { on_the_main_node(); }
    template <class... Rest> void replace_system(Machine, Rest&&...) { on_the_main_node(); }
    template <class E, class... Rest> void on(Machine, Rest&&...) { on_the_main_node(); }
    template <class... Rest> void set_how_often(Machine, Rest&&...) { on_the_main_node(); }
    template <class... Rest> void enable_system(Machine, Rest&&...) { on_the_main_node(); }
    template <class... Rest> void remove_system(Machine, Rest&&...) { on_the_main_node(); }
    std::vector<SystemInfo> systems(Machine) { on_the_main_node(); }

    uint16_t device() const { return uint16_t(calls::device()); }
    uint64_t step_number() const { return calls::step_number(); }
    uint64_t board_step() const { return calls::board_step(); }
    uint64_t event_step() const { return calls::event_step(); }
    double step_seconds() const { return calls::step_seconds(); }

private:
    [[noreturn]] static void on_the_main_node() { fatal("only the main node reads and changes the systems of a machine's tree"); }
    World() = default;
    friend World& the_world();
};

inline World& the_world() {
    static World w;
    return w;
}

// How a system that takes queries creates, deletes and changes entities: written down while it runs, and there once its turn has ended.
class Commands {
public:
    Id create(Id parent = {}) { return the_world().create(parent); }
    template <class T, class... Ts> Id create(Id parent, const T& first, const Ts&... rest) {
        const Id id = create(parent);
        set(id, first);
        (set(id, rest), ...);
        return id;
    }
    void destroy(Id id) {
        all_.push_back([id](World& w) { w.destroy(id); });
    }
    template <class T> void set(Id id, const T& value) {
        all_.push_back([id, value](World& w) { w.set(id, value); });
    }
    template <class T> void remove(Id id) {
        all_.push_back([id](World& w) { w.remove<T>(id); });
    }
    void set_parent(Id id, Id parent) {
        all_.push_back([id, parent](World& w) { w.set_parent(id, parent); });
    }
    template <class E> void send(Id target, const E& event) {
        all_.push_back([target, event](World& w) { w.send(target, event); });
    }
    void apply() {
        for (const auto& command : all_) command(the_world());
    }

private:
    std::vector<std::function<void(World&)>> all_;
};

// Raised for each child of a deleted entity, on every device that applies the delete.
struct ParentGone {
    Id parent;
};

inline Id root(World&) { return Id(calls::root()); }
inline float steps_per_second(World&, float fallback) { return calls::steps_per_second(fallback); }
inline float own_steps_per_second(World&, float fallback) { return calls::own_steps_per_second(fallback); }

} // namespace dv

DV_FIELDS(dv::ParentGone, parent)
DV_LOCAL(dv::ParentGone)
