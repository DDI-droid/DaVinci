#pragma once
#include <string>
#include <vector>

// The agents' code the proofs and measurements compile.
namespace snippets {

// In order, one session: a system on Placement and its own component, definitions, their use, a redefinition, exceptions, a layout, statics.
std::vector<std::string> proofs();
// What a session can go on with after the proofs, each tried alone: its name, then its source.
struct Extra {
    std::string name, source, symbol;
    long value;
};
std::vector<Extra> extras();
// Catches what the snippet before throws and throws its own; dv_deep<n> is how many caught, from the first to this one.
std::string deep(int n);
// Uses what the proofs' first snippets defined, for a session made afresh.
std::string after_renewal();
// Its initializer and its top-level statement each leave a file named after the process they run in.
std::string leaves_a_file();
std::string throws_at_start();
// Calls a function nothing defines; and a function that a second snippet defines again.
std::string missing();
std::string defines_again();
// Breaks its session: it uses a name that doesn't exist.
std::string damaging();
// Ten lines: a component, a function and a system; most use the function of the snippet before.
std::string small(int n);
// Two hundred lines: boids on a grid.
std::string large(int n);
// The n-th snippet of a board: one in ten is large.
std::string board(int n);
std::string loops();

} // namespace snippets
