#pragma once
#include <deque>
#include <functional>
#include <unordered_map>
#include <vector>

#include "davinci/input.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/spatial.hpp"

// Hit testing on one device: element boxes in a spatial index, recent placements, and each element's HitShape.
namespace dv::input {

enum class HitShapeKind : uint8_t { Outline, Box, OpaquePixels, Custom };

// How the hit-test system checks an element; custom shape is a payload of local-space Vec2 path points.
struct HitShape {
    HitShapeKind kind = HitShapeKind::Outline;
    uint8_t pad[7] = {};
    Hash128 shape;
    float threshold = 0;
    uint32_t pad2 = 0;
};

// LAN latency plus the iPad's one step of smoothing, at 60 steps a second.
constexpr uint32_t kDefaultHitHistorySteps = 8;

// How many board steps back hit tests can look, set on the board's root.
struct HitHistory {
    uint32_t steps = kDefaultHitHistorySteps;
    uint32_t pad = 0;
};

enum class Shape : uint8_t { Miss, Hit, Unknown };

// One element under a point, front to back; local is the point in the element's own space.
struct Hit {
    Handle element;
    Vec2 local;
    HitShapeKind kind = HitShapeKind::Outline;
    Shape result = Shape::Hit;
};

// Front first: the reverse of the renderer's drawing order, so the element drawn on top is the one hit.
bool in_front(const WorldPlacement& a, Id ia, const WorldPlacement& b, Id ib, const order::Index& order);

// A board point in an element's own space, from its world placement.
Vec2 to_local(const WorldPlacement& wp, Vec2d p);

// Whether a point is inside a closed outline or within tolerance of its edge; Unknown for an empty outline.
Shape outline_hit(std::span<const Vec2> outline, Vec2 p, float tolerance);

// Which placement a hit test uses for an element that was not here at the step it asks about.
enum class Absent : uint8_t {
    Skip,      // it is not hit, e.g. created after the input
    AsArrived, // the placement it arrived with, e.g. content that loaded while a touch waited for it
};

class Picking {
public:
    Picking(World& w, const order::Index& order) : w_(w), draw_order_(order) {}

    // Kept current by the library as world placements change; a bulk placement keeps no history and is found once `rebuilt` was called.
    void placed(Handle h, const WorldPlacement& now, const WorldPlacement* before, bool bulk = false);
    void removed(Id id);
    void rebuilt();
    // Board steps of placement history kept, from the root's HitHistory.
    uint64_t history_steps();

    // How elements carrying a shape type are hit: the function tests a local point within a tolerance.
    using TypeGetter = std::function<TypeId(World&)>;
    using ShapeFn = std::function<Shape(World&, Id, Vec2 local, float tolerance)>;
    // The alpha at a local point, or a negative value where it is not known here.
    using AlphaFn = std::function<float(World&, Id, Vec2 local)>;
    void hit_shape(TypeGetter shape, ShapeFn fn);
    void alpha_of(TypeGetter shape, AlphaFn fn);

    // The topmost element hit at step for this pointer source.
    const std::vector<Hit>& at(Vec2d p, uint64_t step, Source source, double radius, Absent absent = Absent::Skip);
    // Current screen-space hit in this view's subtree, with the point and radius in screen points.
    const std::vector<Hit>& at_screen(Id view, Vec2 p, Source source, float radius);
    // Every element whose HitShape at step lies within radius of the segment from a to b.
    const std::vector<Handle>& touching(Vec2d a, Vec2d b, uint64_t step, double radius);
    // f(Handle) for each entity that may have a part in the box, now or a few steps ago.
    template <class F> void within(const Box2& box, F&& f) const { index_.query(box, std::forward<F>(f)); }
    Box2 bounds() const { return index_.bounds(); }

private:
    struct Past {
        uint64_t changed = 0;
        bool existed = false;
        WorldPlacement before;
    };
    struct Found {
        Hit hit;
        WorldPlacement wp;
    };
    void forget_old();
    void index_with_history(Handle h, const WorldPlacement& now, bool bulk = false);
    const WorldPlacement* then(Handle h, uint64_t step, Absent absent);
    template <class F> void candidates(const Box2& box, uint64_t step, Absent absent, F&& f);
    Shape tested(Id id, const HitShape& shape, Vec2 local, float tolerance);

    World& w_;
    const order::Index& draw_order_;
    SpatialIndex index_;
    std::unordered_map<uint64_t, std::vector<Past>> past_;
    std::deque<std::pair<uint64_t, Id>> order_;
    uint64_t keep_ = kDefaultHitHistorySteps, keep_read_at_ = ~uint64_t(0);
    std::vector<std::pair<TypeGetter, ShapeFn>> shapes_;
    std::vector<std::pair<TypeGetter, AlphaFn>> alphas_;
    std::vector<Hit> hits_;
    std::vector<Handle> touched_;
};

} // namespace dv::input

DV_FIELDS(dv::input::HitShape, kind, pad, shape, threshold, pad2)
DV_DELIVERY(dv::input::HitShape, ::dv::Delivery::Pushed, shape)
DV_SPARSE(dv::input::HitShape)
DV_FIELDS(dv::input::HitHistory, steps, pad)
DV_SPARSE(dv::input::HitHistory)
