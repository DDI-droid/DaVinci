#include "agent/api.hpp"

// The changed Note of more_notes.cpp, beside a component that boards have with another layout.
struct Note {
    float size = 2.5f;
    int32_t n = 3;
};
DV_FIELDS(Note, size, n)
DV_LOCAL(Note)

namespace falling {
struct Falls {
    double speed = 0;
    float bounce = 0.8f;
};
} // namespace falling
DV_FIELDS(falling::Falls, speed, bounce)

dv::code_process::system("falling notes", [](dv::World& w) {
    w.query<Note, const falling::Falls>().each([](dv::Id, Note& note, const falling::Falls& falls) { note.size = float(falls.speed); });
});
