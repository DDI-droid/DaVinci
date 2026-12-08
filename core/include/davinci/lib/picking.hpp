#pragma once
#include <deque>
#include <functional>
#include <vector>

#include "davinci/input.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/spatial.hpp"

// Hit testing on one device: element boxes in a spatial index, the placements of recent steps, and each element's input rules.
namespace dv::input {

enum class Through : uint8_t { Stop, Pass, Ignore };
enum class HitMode : uint8_t { Shape, Box, Alpha, Node };

// How an element takes pointer input; without it every source hits its shape, a touch stops there, no raw records.
struct InputRules {
    uint8_t accepts = kAllSources;
    Through through = Through::Stop;
    HitMode hit = HitMode::Shape;
    uint8_t raw = 0;
    float alpha = 0;
    uint32_t handles = 0;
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
    HitMode mode = HitMode::Shape;
};

// The front-to-back order of elements: higher layer first, then descendants before their ancestors, then the later id.
bool in_front(const WorldPlacement& a, uint32_t depth_a, Id ia, const WorldPlacement& b, uint32_t depth_b, Id ib);

// A board point in an element's own space, from its world placement.
Vec2 to_local(const WorldPlacement& wp, Vec2d p);

// Whether a point is inside a closed outline or within tolerance of its edge; Unknown for an empty outline.
Shape outline_hit(std::span<const Vec2> outline, Vec2 p, float tolerance);

class Picking {
public:
    explicit Picking(World& w) : w_(w) {}

    // Kept current by the library as world placements change; a bulk placement keeps no history.
    void placed(Handle h, const WorldPlacement& now, const WorldPlacement* before, bool bulk = false);
    void removed(Id id);
    void rebuilt();
    const SpatialIndex& index() const { return index_; }

    // How elements carrying a shape type are hit: the function tests a local point within a tolerance.
    using TypeGetter = std::function<TypeId(World&)>;
    using ShapeFn = std::function<Shape(World&, Id, Vec2 local, float tolerance)>;
    // The alpha at a local point, or a negative value where it is not known here.
    using AlphaFn = std::function<float(World&, Id, Vec2 local)>;
    void hit_shape(TypeGetter shape, ShapeFn fn);
    void alpha_of(TypeGetter shape, AlphaFn fn);

    // Elements under p as they were at step, front to back, for one source, after stop, pass and ignore.
    std::vector<Hit> at(Vec2d p, uint64_t step, Source source, double radius);
    // Every element whose shape at step lies within radius of p, whatever its input rules.
    std::vector<Handle> touching(Vec2d p, uint64_t step, double radius);
    // The world placement an element had at a step, or none if it did not exist then.
    std::optional<WorldPlacement> placement_at(Handle h, uint64_t step);

private:
    struct Earlier {
        uint64_t changed = 0;
        Id id;
        bool existed = false;
        WorldPlacement before;
    };
    uint64_t kept_steps();
    void forget_old();
    template <class F> void candidates(const Box2& box, uint64_t step, F&& f);
    bool tested(Id id, const WorldPlacement& wp, const InputRules& rules, Vec2 local, float tolerance);
    uint32_t depth(Id id) const;

    World& w_;
    SpatialIndex index_;
    std::deque<Earlier> history_;
    std::vector<std::pair<TypeGetter, ShapeFn>> shapes_;
    std::vector<std::pair<TypeGetter, AlphaFn>> alphas_;
};

} // namespace dv::input

DV_FIELDS(dv::input::InputRules, accepts, through, hit, raw, alpha, handles)
DV_SPARSE(dv::input::InputRules)
DV_FIELDS(dv::input::HitHistory, steps, pad)
DV_SPARSE(dv::input::HitHistory)
