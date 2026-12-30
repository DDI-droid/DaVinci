#include "davinci/render/world_data.hpp"

#include <algorithm>
#include <cmath>

namespace dv::render {

ViewParams view_of(const ViewState& view, const Screen& screen) { return {view.camera, view.zoom, screen.size, screen.scale}; }

Vec2 pixel_of(const ViewParams& v, Vec3d board) {
    double x = (board.x - v.camera.x) * v.zoom + v.screen.x / 2.0;
    double y = (board.y - v.camera.y) * v.zoom + v.screen.y / 2.0;
    return {float(x * v.scale), float(y * v.scale)};
}

bool in_view(const ViewParams& v, const WorldPlacement& at, bool has_bounds) {
    if (!has_bounds) return true;
    double half_w = v.screen.x / 2.0 / v.zoom, half_h = v.screen.y / 2.0 / v.zoom;
    return at.bmax.x >= v.camera.x - half_w && at.bmin.x <= v.camera.x + half_w && at.bmax.y >= v.camera.y - half_h &&
           at.bmin.y <= v.camera.y + half_h;
}

double halvings_shown(const ViewParams& v, const WorldPlacement& at) {
    constexpr double kMost = 8;
    const double pixels = std::max(std::abs(at.scale.x), std::abs(at.scale.y)) * double(v.zoom) * v.scale;
    return std::clamp(-std::log2(pixels), 0.0, kMost);
}

Vec3d board_of(const ViewParams& v, Vec2 pixel) {
    double x = (double(pixel.x) / v.scale - v.screen.x / 2.0) / v.zoom + v.camera.x;
    double y = (double(pixel.y) / v.scale - v.screen.y / 2.0) / v.zoom + v.camera.y;
    return {x, y, v.camera.z};
}

Split split(Vec3d p) {
    Vec3 hi{float(p.x), float(p.y), float(p.z)};
    return {hi, {float(p.x - hi.x), float(p.y - hi.y), float(p.z - hi.z)}};
}

// Clip space spans 2 units across the target: zoom * scale pixels per board unit, over half the target in pixels.
ViewData view_data(const ViewParams& v, uint32_t width, uint32_t height, bool clip_y_down) {
    Split c = split(v.camera);
    float per_unit = v.zoom * v.scale;
    float clip_x = 2.f * per_unit / float(width);
    float clip_y = 2.f * per_unit / float(height) * (clip_y_down ? 1.f : -1.f);
    return {
        {c.hi.x, c.hi.y, c.hi.z, v.zoom},
        {c.lo.x, c.lo.y, c.lo.z, v.scale},
        {v.screen.x, v.screen.y, float(width), float(height)},
        {clip_x, clip_y, 0, 0},
    };
}

TimeData time_data(uint64_t step, float step_rate) {
    double seconds = double(step) / step_rate;
    float hi = float(seconds);
    return {uint32_t(step), uint32_t(step >> 32), hi, float(seconds - hi), step_rate, {}};
}

TimeData time_data(World& w) { return time_data(w.board_step(), steps_per_second(w)); }

ElementData element_data(Id id, const WorldPlacement& at, const Bounds& local) {
    Split p = split(at.pos);
    ElementData e;
    e.pos_hi = {p.hi.x, p.hi.y, p.hi.z, float(at.layer)};
    e.pos_lo = {p.lo.x, p.lo.y, p.lo.z, 0};
    e.rot = {at.rot.x, at.rot.y, at.rot.z, at.rot.w};
    e.scale = {at.scale.x, at.scale.y, at.scale.z, 0};
    e.bmin = {local.min.x, local.min.y, local.min.z, 0};
    e.bmax = {local.max.x, local.max.y, local.max.z, 0};
    e.id[0] = uint32_t(id.v);
    e.id[1] = uint32_t(id.v >> 32);
    return e;
}

} // namespace dv::render
