#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

#include "davinci/framework.hpp"

// Where an entity is on the board, from its Placement and those of its parents; agents' code for an iPad is compiled with it too.
namespace dv {

// An entity's placement in board space, computed on each device from the Placement chain. Never synced or saved.
struct WorldPlacement {
    Vec3d pos;
    Quat rot;
    Vec3 scale{1, 1, 1};
    int32_t layer = 0;
    // The Placement's order key, so draw order and hit order read it from the world placement.
    uint8_t order[16] = {};
    Vec3d bmin, bmax;
};

inline Vec3 rotate(const Quat& q, const Vec3& v) {
    float tx = 2 * (q.y * v.z - q.z * v.y), ty = 2 * (q.z * v.x - q.x * v.z), tz = 2 * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz), v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

// In double, for positions on the board, which keep their precision far from the origin.
inline Vec3d rotate_double(const Quat& q, const Vec3d& v) {
    double x = q.x, y = q.y, z = q.z, w = q.w;
    double tx = 2 * (y * v.z - z * v.y), ty = 2 * (z * v.x - x * v.z), tz = 2 * (x * v.y - y * v.x);
    return {v.x + w * tx + (y * tz - z * ty), v.y + w * ty + (z * tx - x * tz), v.z + w * tz + (x * ty - y * tx)};
}

inline Quat multiply(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// Scale applies per axis before rotation; world bounds are the box around the eight transformed local corners, or the world position without bounds.
inline WorldPlacement compose(const WorldPlacement& parent, const Placement& local, const Bounds* bounds = nullptr) {
    WorldPlacement out;
    Vec3d scaled{local.pos.x * parent.scale.x, local.pos.y * parent.scale.y, local.pos.z * parent.scale.z};
    Vec3d moved = rotate_double(parent.rot, scaled);
    out.pos = {parent.pos.x + moved.x, parent.pos.y + moved.y, parent.pos.z + moved.z};
    out.rot = multiply(parent.rot, local.rot);
    out.scale = {parent.scale.x * local.scale.x, parent.scale.y * local.scale.y, parent.scale.z * local.scale.z};
    out.layer = local.layer;
    std::memcpy(out.order, local.order, sizeof(out.order));
    out.bmin = {INFINITY, INFINITY, INFINITY};
    out.bmax = {-INFINITY, -INFINITY, -INFINITY};
    Bounds b = bounds && bounds->min.x <= bounds->max.x ? *bounds : Bounds{Vec3{}, Vec3{}};
    for (int c = 0; c < 8; ++c) {
        Vec3 v{c & 1 ? b.max.x : b.min.x, c & 2 ? b.max.y : b.min.y, c & 4 ? b.max.z : b.min.z};
        Vec3 r = rotate(out.rot, {v.x * out.scale.x, v.y * out.scale.y, v.z * out.scale.z});
        Vec3d p{out.pos.x + r.x, out.pos.y + r.y, out.pos.z + r.z};
        out.bmin = {std::min(out.bmin.x, p.x), std::min(out.bmin.y, p.y), std::min(out.bmin.z, p.z)};
        out.bmax = {std::max(out.bmax.x, p.x), std::max(out.bmax.y, p.y), std::max(out.bmax.z, p.z)};
    }
    return out;
}

namespace board {

// The WorldPlacement an entity has once this step ends, or none without a Placement; only the bounds of a shape changed in this step, and the order key of an entity made in it, aren't known yet.
inline std::optional<WorldPlacement> world_placement_now(World& w, Id id) {
    const Placement* own = w.get<Placement>(id);
    if (!own) return std::nullopt;
    return compose(world_placement_now(w, w.parent(id)).value_or(WorldPlacement{}), *own, w.get<Bounds>(id));
}

} // namespace board
} // namespace dv

DV_FIELDS(dv::WorldPlacement, pos, rot, scale, layer, order, bmin, bmax)
