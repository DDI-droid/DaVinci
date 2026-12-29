#pragma once
#include <functional>

#include "davinci/lib/interact.hpp"
#include "davinci/spatial.hpp"

// The lasso: the Pencil circles things on the board, and a finger or the Pencil then moves them together.
namespace dv::input {

// The lasso, a component of a ready-made tool entity.
struct Lasso {
    // It picks each thing of which more than this share lies inside the loop.
    float inside = 0.5f;
    // The look of its loop and of the frame around the selection, in screen points; the colour is iPadOS's blue.
    Vec4 color{0, 0.478f, 1, 1};
    float thickness = 1.5f;
    float dash = 6;
    float gap = 4;
    // From what is selected to the frame.
    float margin = 12;
};

// On an entity a loop picked, or agents' code chose: the view it is selected in. It isn't saved, and no other iPad gets it.
struct Selected {
    Id viewer;
};

constexpr uint32_t kMostLoopPoints = 1024;

// On an iPad's view while the Pencil circles things: the line so far, on the board. It never leaves the iPad.
struct LassoLoop {
    uint32_t count = 0;
    // Set once the Pencil lifts; a tap beside the selection is a closed loop around nothing.
    uint32_t closed = 0;
    Vec2d points[kMostLoopPoints] = {};
};

// On an iPad's view while its selection is dragged, from one board point to another. It never leaves the iPad.
struct SelectionDrag {
    // Began until the drag is over, then how it ended.
    Stage stage = Stage::Began;
    // Whether the finger moved since dv.selection last looked.
    uint8_t moved = 1;
    uint8_t pad[6] = {};
    uint64_t step = 0;
    Vec2d from, to;
};

// The lasso of a view, whichever tool is in use; the usual one while the view has none.
Lasso lasso_of(World& w, Id view);

// Where an entity is, as WorldPlacement says or as it is drawn.
using PlaceOf = std::function<const WorldPlacement*(Id)>;
// The frame around what a view has selected, on the board; empty when that is nothing, or without dv.selection, which would drag it.
Box2 selection_frame(World& w, Id viewer, double zoom, const PlaceOf& place);

// Whether this touch may move what the iPad has selected: a finger or the lasso's Pencil inside the frame, with something in it that may be moved.
bool moves_selection(Router& r, const Input& down);

void register_lasso(World& w);
// The loop's and the frame's recognizers, and the systems that pick, move and let go: "dv.lasso", "dv.selection" and "dv.selection.tool".
void install_lasso(Router& router);

} // namespace dv::input

DV_FIELDS(dv::input::Lasso, inside, color, thickness, dash, gap, margin)
DV_SPARSE(dv::input::Lasso)
DV_FIELDS(dv::input::Selected, viewer)
DV_SPARSE(dv::input::Selected)
DV_FIELDS(dv::input::LassoLoop, count, closed, points)
DV_LOCAL(dv::input::LassoLoop)
DV_FIELDS(dv::input::SelectionDrag, stage, moved, pad, step, from, to)
DV_LOCAL(dv::input::SelectionDrag)
