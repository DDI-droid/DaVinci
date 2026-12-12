#pragma once
#include <functional>
#include <string>
#include <string_view>

#include "davinci/world.hpp"

// What agent code calls from a snippet's top level, compiled into the board process.
namespace dv::board_process {

// Runs `action` on the board's world in the board process's next turn, once: never again when the session reloads.
void once(std::function<void(World&)> action);

// A system: fn runs every board step as one turn in the systems' order; re-registering a name replaces it.
void system(std::string name, std::function<void(World&)> fn);

// What on() registers, with E known only by how to describe it.
void observe(std::string name, TypeDesc (*describe)(), World::ObserverFn fn);

// An observer: fn(World&, Id, const E&) per event of type E on node-owned elements, one turn per round.
template <class E, class F> void on(std::string name, F&& fn) {
    observe(std::move(name), &describe_registered<E>,
            [fn = std::forward<F>(fn)](World& w, Id id, const void* e) { fn(w, id, *static_cast<const E*>(e)); });
}

// Adds to what the Clang CLI reports for the snippet or the once-action running now.
void print(std::string_view text);

} // namespace dv::board_process
