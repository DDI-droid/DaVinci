#pragma once
#include <string>

// The larger pieces of agents' code the tests compile.
namespace snippets {

// Ten lines: a component, a function and a system "drift-<n>"; most use the function of the snippet before.
std::string small(int n);
// The same with a field that isn't there, a slip an agent makes.
std::string misspelled(int n);
// Two hundred lines: boids on a grid, with a system "boids-steer-<n>".
std::string large(int n);
// The n-th snippet of a board: one in ten is large.
std::string board(int n);
// Catches what the snippet before throws and throws its own; dv_deep<n> is how many were thrown.
std::string deep(int n);
// Code Clang needs years for.
std::string endless();

} // namespace snippets
