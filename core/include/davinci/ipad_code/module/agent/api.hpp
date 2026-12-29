#pragma once
#include <string_view>

#include "davinci/world.hpp"

// What agents' code for an iPad calls from its top level, and how the iPad starts it.
namespace dv::code_process {

using dv::every;
using dv::once;
using dv::once_after;

namespace detail {
// A system's function, and what gives it what it takes.
struct SystemCode {
    void (*give)(void (*run)());
    void (*run)();
};
template <class P> struct Given;
template <class... Ts> struct Given<Query<Ts...>> {
    static Query<Ts...> with(Commands&) { return {}; }
};
template <> struct Given<Commands&> {
    static Commands& with(Commands& c) { return c; }
};
inline void give_world(void (*run)()) { reinterpret_cast<void (*)(World&)>(run)(the_world()); }
template <class... Ps> void give_queries(void (*run)()) {
    Commands commands;
    reinterpret_cast<void (*)(Ps...)>(run)(Given<Ps>::with(commands)...);
    commands.apply();
}
template <class... Ps> SystemCode with_queries(void (*run)(Ps...)) { return {&give_queries<Ps...>, reinterpret_cast<void (*)()>(run)}; }

template <class F> const SystemCode* system_code(F run) {
    using Run = void (*)(World&);
    constexpr bool kWorld = std::is_convertible_v<F, Run>;
    static_assert(kWorld || requires { with_queries(+run); }, "a system is a function or a lambda that takes a dv::World&, or queries and dv::Commands&, and captures nothing: what it keeps belongs in components");
    if constexpr (kWorld) return new SystemCode{&give_world, reinterpret_cast<void (*)()>(Run(run))};
    else if constexpr (requires { with_queries(+run); }) return new SystemCode(with_queries(+run));
    else return nullptr;
}
} // namespace detail

// A system: run(World&), or run(Query<Pos, const Vel>, Commands&), takes one turn in its place in the step, every step unless how_often says otherwise.
template <class F> void system(std::string_view name, F run, HowOften how_often = {}) {
    calls::system(name.data(), name.size(), detail::system_code(run), how_often.once, how_often.seconds);
}

namespace detail {
// Where the iPad puts the event that is about to be heard.
template <class E> alignas(E) inline std::byte event[sizeof(E)];
template <class E> void hear(void (*fn)(), uint64_t id) {
    reinterpret_cast<void (*)(World&, Id, const E&)>(fn)(the_world(), Id(id), *reinterpret_cast<const E*>(event<E>));
}
} // namespace detail

// An observer: fn(World&, Id, const E&) takes one turn for each event of type E.
template <class E, class F> void on(std::string_view name, F fn) {
    using Heard = void (*)(World&, Id, const E&);
    static_assert(std::is_convertible_v<F, Heard>, "an observer is a function or a lambda that takes a dv::World&, a dv::Id and the event, and captures nothing: what it keeps belongs in components");
    if constexpr (std::is_convertible_v<F, Heard>)
        calls::on(name.data(), name.size(), dv::detail::add_type<E>(), &detail::hear<E>, reinterpret_cast<void (*)()>(Heard(fn)), detail::event<E>);
}

// For whoever sent this code.
inline void print(std::string_view text) { calls::print(text.data(), text.size()); }

} // namespace dv::code_process

// Where the standard library can't go on, such as at a new without memory for it, the turn ends.
void std::__libcpp_verbose_abort(const char* why, ...) { dv::calls::stop(why, __builtin_strlen(why)); }
extern "C" void* __cxa_allocate_exception(size_t) { std::__libcpp_verbose_abort("the standard library threw an error, such as for want of memory"); }
extern "C" void __cxa_throw(void*, void*, void (*)(void*)) { __builtin_trap(); }

#define DV_ANSWER(name) extern "C" __attribute__((export_name(#name)))

extern "C" void __wasm_call_ctors();
// The code's top level, once, as it loads.
DV_ANSWER(load) void dv_load() { __wasm_call_ctors(); }
DV_ANSWER(run) void dv_run(const dv::code_process::detail::SystemCode* system) { system->give(system->run); }
DV_ANSWER(hear) void dv_hear(void (*hear)(void (*)(), uint64_t), void (*fn)(), uint64_t id) { hear(fn, id); }
