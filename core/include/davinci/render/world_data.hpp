#pragma once
#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"

// The values a render description binds from the world, laid out as shaders/davinci.slang declares them.
namespace dv::render {

// One screen's rendering of a view: centre board point, screen in points and pixels per point; y down.
struct ViewParams {
    Vec3d camera;
    float zoom = 1;
    Vec2 screen;
    float scale = 1;
    Id viewer;
};

ViewParams view_of(const ViewState& view, const Screen& screen);
// The pixel a board point falls on, and back: screen point = (board - camera) * zoom + screen / 2.
Vec2 pixel_of(const ViewParams& v, Vec3d board);
Vec3d board_of(const ViewParams& v, Vec2 pixel);
// Whether the view shows some of an entity's bounds on the board; one without bounds always counts as shown.
bool in_view(const ViewParams& v, const WorldPlacement& at, bool has_bounds);
// How often the sides of a picture can be halved while it has a pixel for each on the screen, shown one point for each of its own.
double halvings_shown(const ViewParams& v, const WorldPlacement& at);
// One is kept until it has so many halvings fewer than it can have, so that none changes back and forth between two sizes.
constexpr double kSpareHalvings = 1.5;

// A double as a float and the float remainder, so positions far from the origin keep their precision on the GPU.
struct Split {
    Vec3 hi, lo;
};
Split split(Vec3d p);

struct ViewData {
    Vec4 camera_hi;
    Vec4 camera_lo;
    Vec4 screen;
    Vec4 clip;
};

// Seconds since step 0 split like positions, so old boards keep sub-frame precision on the GPU.
struct TimeData {
    uint32_t step_lo = 0, step_hi = 0;
    float seconds_hi = 0, seconds_lo = 0;
    float step_rate = 0;
    float pad[3] = {};
};

struct ElementData {
    Vec4 pos_hi;
    Vec4 pos_lo;
    Vec4 rot;
    Vec4 scale;
    Vec4 bmin;
    Vec4 bmax;
    uint32_t id[4] = {};
};

static_assert(sizeof(ViewData) == 64 && sizeof(TimeData) == 32 && sizeof(ElementData) == 112);

// A target of width x height pixels; clip_y_down is the device's clip-space convention.
ViewData view_data(const ViewParams& v, uint32_t width, uint32_t height, bool clip_y_down);
TimeData time_data(World& w);
TimeData time_data(uint64_t step, float step_rate);
ElementData element_data(Id id, const WorldPlacement& at, const Bounds& local);

} // namespace dv::render
