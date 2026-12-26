// The loops Clang-REPL compiles, by themselves, to look at the machine code.
#include "davinci/world.hpp"
#define NAME(f) repl_##f
#include "repl_structs.inc"
#include "repl_loops.inc"
extern "C" void NAME(tracked_some)(dv::World* w, float*) {
    uint32_t i = 0;
    w->query<Place>().each_tracked([&](dv::Id, dv::Mut<Place> p) {
        if ((i++ & 63) == 0) p->x += 1;
    });
}
