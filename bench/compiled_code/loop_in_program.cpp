#include "loop.hpp"

// Compiled into the program once by its own compiler and once by Clang, which also compiles the snippets.
#define DV_CAT_(a, b) a##b
#define DV_CAT(a, b) DV_CAT_(a, b)
namespace {
struct InProgram;
}
extern "C" void DV_CAT(dv_glide_, DV_COMPILER)(dv::World& w) { bench::glide<InProgram>(w); }
extern "C" void DV_CAT(dv_touch_, DV_COMPILER)(dv::World& w) { bench::touch<InProgram>(w); }
