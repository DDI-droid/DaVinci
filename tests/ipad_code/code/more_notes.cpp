#include "agent/api.hpp"

// The Note of notes.cpp, which its author has changed since.
struct Note {
    float size = 2.5f;
    int32_t n = 3;
};
DV_FIELDS(Note, size, n)
DV_LOCAL(Note)

dv::code_process::system("more notes", [](dv::World& w) {
    if (auto note = w.try_write<Note>(dv::root(w))) ++note->n;
});
