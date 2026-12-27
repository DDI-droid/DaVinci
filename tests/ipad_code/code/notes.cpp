#include "agent/api.hpp"

struct Note {
    int32_t n = 3;
};
DV_FIELDS(Note, n)
DV_LOCAL(Note)

dv::code_process::system("notes", [](dv::World& w) { w.set(dv::root(w), Note{7}); }, dv::code_process::once());
