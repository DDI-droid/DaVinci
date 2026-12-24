#pragma once
#include <functional>
#include <memory>

#include "davinci/lib/interact.hpp"

// Ink's side of input: drawing strokes, the partial eraser's cuts, outline hits and late settled pen values.
namespace dv::ink_input {

// The ink tool, a component of a ready-made tool element: the Pencil draws with this brush while it is active.
struct InkTool {
    ink::Brush brush;
};

// The partial eraser, a component of a ready-made tool element: it cuts strokes it reaches; radius in screen points.
struct PartialEraser {
    float radius = 8;
    uint32_t pad = 0;
    Hash128 writes;
};

// A partial erase of a stroke, raised on it for the ink code of the machine whose tree holds it: the eraser's path in board space.
struct Cut {
    uint64_t step = 0;
    Id viewer;
    Vec2d from, to;
    double radius = 0;
};

// Ink code's hook for a settled pen value: the stroke and the index of the sample whose estimates it replaces.
using SettleFn = std::function<void(World&, Id stroke, uint32_t sample, const input::Input& settled)>;

struct Settings {
    // The brush of strokes drawn with no ink tool active.
    ink::Brush brush;
    // Called for each settled value of a sample this iPad drew; empty means ink::settle_sample.
    SettleFn settle;
};

void register_types(World& w);
// Ink outlines are hit by their shape.
void register_hits(input::Picking& picking);
// The ink recognizer on the board, the partial eraser, and settled values reaching the strokes they belong to.
void install(input::Router& router, input::Holds& holds, Settings settings = {});

} // namespace dv::ink_input

DV_FIELDS(dv::ink_input::InkTool, brush)
DV_SPARSE(dv::ink_input::InkTool)
DV_FIELDS(dv::ink_input::PartialEraser, radius, pad, writes)
DV_SPARSE(dv::ink_input::PartialEraser)
DV_FIELDS(dv::ink_input::Cut, step, viewer, from, to, radius)
DV_LOCAL(dv::ink_input::Cut)
