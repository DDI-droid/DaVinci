#pragma once
#include <memory>
#include <span>
#include <vector>

#include "davinci/base.hpp"

// Pen stroke shaping. Points are x, y, pressure; a negative pressure means the pen reported none.
namespace dv::freehand {

struct Options {
    double size = 8;
    double thinning = 0.5;
    double smoothing = 0.5;
    double streamline = 0.5;
    bool simulate_pressure = false;
    // The stroke is finished: its last point is used as is instead of being smoothed toward.
    bool last = false;
};

// The outline polygon of a whole stroke.
std::vector<Vec2> outline(std::span<const Vec3> points, const Options& o);

// Shapes a stroke while it is drawn; each frame redoes only the end of the outline and the caps.
class Live {
public:
    explicit Live(const Options& o);
    ~Live();
    void reset();
    // All points so far (each call passes the same prefix plus new points). Returns the full outline polygon.
    const std::vector<Vec2>& frame(std::span<const Vec3> points);
    // Outline points per side that never change again, from the start of the stroke.
    std::span<const Vec2> settled_left() const;
    std::span<const Vec2> settled_right() const;
    // The rest of the polygon: live()[0, split()) comes before the reversed right side; empty after a fallback frame.
    std::span<const Vec2> live() const;
    size_t split() const;

private:
    void restart();
    struct State;
    std::unique_ptr<State> s_;
};

} // namespace dv::freehand
