#pragma once
#include <functional>
#include <string>
#include <string_view>

#include "davinci/world.hpp"

// What agent code calls from a snippet's top level, compiled into the code process.
namespace dv::code_process {

using dv::every;
using dv::once;
using dv::once_after;

// A system: fn runs as one turn in the systems' order, every step unless how_often says otherwise. A name that is taken is refused, with a notice.
void system(std::string name, std::function<void(World&)> fn, HowOften how_often = {});

// A system without a name that runs once, in the step its snippet arrives in; what it prints comes back with the snippet's answer.
void once(std::function<void(World&)> fn);

// New code for a system that is there, one of DaVinci's own too: it keeps its place and its settings. The few that have to see every step can't be changed; the notice says why.
void replace_system(std::string name, std::function<void(World&)> fn);

void set_how_often(std::string name, HowOften how_often);

// Switches everything this agent wrote on or off, systems and observers. The list of systems is World::systems(), in a turn.
void enable_author(uint16_t agent, bool on);

// What on() registers, with E known only by how to describe it.
void observe(std::string name, TypeDesc (*describe)(), World::ObserverFn fn);

// An observer: fn(World&, Id, const E&) per event of type E on the main node's entities; an agent's observers take one turn per round.
template <class E, class F> void on(std::string name, F&& fn) {
    observe(std::move(name), &describe_registered<E>,
            [fn = std::forward<F>(fn)](World& w, Id id, const void* e) { fn(w, id, *static_cast<const E*>(e)); });
}

// Adds to what the Clang CLI reports for the snippet, or its once(), running now.
void print(std::string_view text);

} // namespace dv::code_process
