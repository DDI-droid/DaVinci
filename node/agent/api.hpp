#pragma once
#include <string>
#include <string_view>

#include "davinci/copy.hpp"
#include "davinci/world.hpp"

// What agent code calls from a snippet's top level, compiled into the code process.
namespace dv::code_process {

using dv::also_existing;
using dv::asynchronous;
using dv::every;
using dv::once;
using dv::once_after;

// A system: fn(World&) takes one turn in the systems' order, every step unless how_often says otherwise. One that takes only queries, as fn(Query<Pos, const Vel>, Commands&), runs beside others that don't write what it uses. A name that is taken is refused, with a notice.
void system(std::string name, SystemCode fn, HowOften how_often = {});

// A system of one entity, which it is given in the call and goes away with.
void system(Id entity, std::string name, EntityFn fn, HowOften how_often = {});

// A system that runs beside the steps until it returns, on a copy of the ECS and in a process of its own: pull, push and wait (davinci/copy.hpp).
void system(std::string name, SystemFn fn, Asynchronous);

// The same in the tree of a machine, where a name is one system or one observer. For an iPad the code is compiled to WebAssembly too, so its name is a string literal.
void system(Machine machine, std::string name, SystemCode fn, HowOften how_often = {});
void system(Machine machine, std::string name, SystemFn fn, Asynchronous);
void replace_system(Machine machine, std::string name, SystemCode fn);

// A system without a name that runs once, in the step its snippet arrives in; what it prints comes back with the snippet's answer.
void once(SystemCode fn);

// New code for a system that is there: it keeps its place and its settings. A few of DaVinci's own can't be changed; the notice says why.
void replace_system(std::string name, SystemCode fn);

void set_how_often(std::string name, HowOften how_often);

// Switches everything this agent wrote on or off, systems and observers, also on iPads. The list of systems is World::systems(), in a turn.
void enable_author(uint16_t agent, bool on);

// What the calls below register, with E or T known only by how to describe it. A name that another agent has is refused, with a notice.
void observe(World::Hears what, Id entity, std::string name, TypeDesc (*describe)(), World::ObserverFn fn, Existing existing = Existing::Skip);
void observe(Machine machine, std::string name, TypeDesc (*describe)(), World::ObserverFn fn);

// An observer of one entity, which it goes away with: fn(World&, Id, const E&) per event of type E that the entity gets.
template <class E, class F> void on(Id entity, std::string name, F&& fn) {
    observe(World::Hears::Event, entity, std::move(name), &describe_registered<E>, dv::detail::with_value<E>(std::forward<F>(fn)));
}
// An observer of all of the main node's entities. An agent's observers, of whatever they hear, take one turn per round.
template <class E, class F> void on(std::string name, F&& fn) { on<E>(Id{}, std::move(name), std::forward<F>(fn)); }
// An observer in the tree of a machine, as system() has it; an iPad's hears the events of that iPad, such as a tap.
template <class E, class F> void on(Machine machine, std::string name, F&& fn) {
    observe(machine, std::move(name), &describe_registered<E>, dv::detail::with_value<E>(std::forward<F>(fn)));
}

// fn(World&, Id) when an entity gets a T, with also_existing also if it has one. The T or the entity can be gone by then: check what get gives.
template <class T, class F> void on_add(Id entity, std::string name, F&& fn, Existing existing = Existing::Skip) {
    observe(World::Hears::Added, entity, std::move(name), &describe_registered<T>, dv::detail::with_entity(std::forward<F>(fn)), existing);
}
template <class T, class F> void on_add(std::string name, F&& fn, Existing existing = Existing::Skip) {
    on_add<T>(Id{}, std::move(name), std::forward<F>(fn), existing);
}

// fn(World&, Id, const T&) when a T is new to its entity or its value is really different, not when code only visited it.
template <class T, class F> void on_set(Id entity, std::string name, F&& fn, Existing existing = Existing::Skip) {
    observe(World::Hears::Changed, entity, std::move(name), &describe_registered<T>, dv::detail::with_value<T>(std::forward<F>(fn)), existing);
}
template <class T, class F> void on_set(std::string name, F&& fn, Existing existing = Existing::Skip) {
    on_set<T>(Id{}, std::move(name), std::forward<F>(fn), existing);
}

// fn(World&, Id, const T&) with the last value, when an entity loses its T or is deleted.
template <class T, class F> void on_remove(Id entity, std::string name, F&& fn) {
    observe(World::Hears::Removed, entity, std::move(name), &describe_registered<T>, dv::detail::with_value<T>(std::forward<F>(fn)));
}
template <class T, class F> void on_remove(std::string name, F&& fn) { on_remove<T>(Id{}, std::move(name), std::forward<F>(fn)); }

// The shader this Slang makes, for a description's pipelines; the text is a string literal. Call it again rather than keep the hash: an unused shader is freed.
Hash128 shader(World& w, const char* slang);

// For whoever wrote the code that prints: with the answer to its snippet, or as a notice once that has gone.
void print(std::string_view text);

} // namespace dv::code_process
