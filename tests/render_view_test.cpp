#include <doctest/doctest.h>

#include <cmath>

#include "davinci/render/world_data.hpp"

using namespace dv;
using namespace dv::render;

namespace {

// What the shader does with a board point (davinci.slang: from_camera, clip_position), then the rasterizer's
// clip-to-pixel step, for a device whose clip y points down or up.
Vec2 pixel_through_clip(const ViewData& v, Vec3d board, uint32_t width, uint32_t height, bool clip_y_down) {
    Split p = split(board);
    double off_x = double(p.hi.x - v.camera_hi.x) + double(p.lo.x - v.camera_lo.x);
    double off_y = double(p.hi.y - v.camera_hi.y) + double(p.lo.y - v.camera_lo.y);
    double cx = off_x * v.clip.x, cy = off_y * v.clip.y;
    double py = clip_y_down ? (cy + 1) / 2 * height : (1 - cy) / 2 * height;
    return {float((cx + 1) / 2 * width), float(py)};
}

} // namespace

TEST_CASE("render view: screen point = (board - camera) * zoom + screen / 2, in pixels at the viewer's scale") {
    ViewParams v{{100, -50, 0}, 2.f, {800, 600}, 2.f};
    Vec2 centre = pixel_of(v, v.camera);
    CHECK(centre.x == doctest::Approx(800));
    CHECK(centre.y == doctest::Approx(600));
    Vec2 p = pixel_of(v, {110, -40, 0});
    CHECK(p.x == doctest::Approx((10 * 2 + 400) * 2));
    CHECK(p.y == doctest::Approx((10 * 2 + 300) * 2));
    Vec3d back = board_of(v, p);
    CHECK(back.x == doctest::Approx(110));
    CHECK(back.y == doctest::Approx(-40));
}

TEST_CASE("render view: a board point lands on the same pixel in the renderer as in the input convention") {
    const uint32_t width = 1600, height = 1200;
    for (Vec3d camera : {Vec3d{0, 0, 0}, Vec3d{-321.5, 77.25, 0}, Vec3d{1e7, -3e6, 0}}) {
        ViewParams v{camera, 1.5f, {800, 600}, 2.f};
        for (bool down : {true, false}) {
            ViewData vd = view_data(v, width, height, down);
            for (Vec3d d : {Vec3d{0, 0, 0}, Vec3d{12.25, -7.5, 0}, Vec3d{-200, 150, 0}}) {
                Vec3d board{camera.x + d.x, camera.y + d.y, 0};
                Vec2 want = pixel_of(v, board);
                Vec2 got = pixel_through_clip(vd, board, width, height, down);
                CHECK(std::abs(got.x - want.x) < 1e-2f);
                CHECK(std::abs(got.y - want.y) < 1e-2f);
            }
        }
    }
}

TEST_CASE("render view: a world placement keeps a child's position in double precision far from the origin") {
    WorldPlacement board;
    Placement local;
    local.pos = {1e7 + 0.125, -3e6 - 0.625, 0};
    WorldPlacement at = compose(board, local);
    CHECK(at.pos.x == local.pos.x);
    CHECK(at.pos.y == local.pos.y);
    WorldPlacement parent = at;
    Placement child;
    child.pos = {0.375, -0.25, 0};
    WorldPlacement nested = compose(parent, child);
    CHECK(nested.pos.x == local.pos.x + 0.375);
    CHECK(nested.pos.y == local.pos.y - 0.25);
}

TEST_CASE("render view: a split position keeps its precision far from the origin") {
    Vec3d far{1e7 + 0.125, -3e6 - 0.0625, 0};
    Split s = split(far);
    CHECK(double(s.hi.x) + double(s.lo.x) == far.x);
    CHECK(double(s.hi.y) + double(s.lo.y) == far.y);
}

TEST_CASE("render view: time since step 0 is split like positions, so a board running for weeks keeps sub-millisecond steps") {
    constexpr float kRate = 60;
    constexpr double kMillisecond = 1e-3;
    for (uint64_t step : {uint64_t(0), uint64_t(36) * 3600 * 60, uint64_t(21) * 24 * 3600 * 60 + 1}) {
        TimeData t = time_data(step, kRate);
        double exact = double(step) / kRate;
        INFO(step);
        CHECK(std::abs(double(t.seconds_hi) + double(t.seconds_lo) - exact) < kMillisecond);
        CHECK((uint64_t(t.step_hi) << 32 | t.step_lo) == step);
    }
    TimeData next = time_data(uint64_t(21) * 24 * 3600 * 60 + 2, kRate);
    TimeData now = time_data(uint64_t(21) * 24 * 3600 * 60 + 1, kRate);
    double step_seconds = (double(next.seconds_hi) - double(now.seconds_hi)) + (double(next.seconds_lo) - double(now.seconds_lo));
    CHECK(std::abs(step_seconds - 1.0 / kRate) < kMillisecond);
}
