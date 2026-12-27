#pragma once
#include <unordered_set>

#include "davinci/framework.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/lib/text.hpp"

namespace dv {

namespace input {
class Picking;
}

// An element's placement in board space, computed on each device from the Placement chain. Never synced or saved.
struct WorldPlacement {
    Vec3d pos;
    Quat rot;
    Vec3 scale{1, 1, 1};
    int32_t layer = 0;
    // The Placement's order key, so draw order and hit order read it from the world placement.
    uint8_t order[16] = {};
    Vec3d bmin, bmax;
};

Vec3 rotate(const Quat& q, const Vec3& v);
// In double, for positions on the board, which keep their precision far from the origin.
Vec3d rotate_double(const Quat& q, const Vec3d& v);
Quat multiply(const Quat& a, const Quat& b);
// Without bounds, an element's world bounds are its world position.
WorldPlacement compose(const WorldPlacement& parent, const Placement& local, const Bounds* bounds = nullptr);

namespace board {

// Presence, such as another user's pen: live and never saved; agent code decides when it goes.
struct Presence {};

// The colour under the board's elements, set on the board element; white when absent.
struct Background {
    Vec4 color{1, 1, 1, 1};
};

// The board's background colour: its Background, or white.
Vec4 background(World& w);

// Makes id presence: synced live every step and never saved.
void presence(World& w, Id id);

// The library on one device: its systems, its default observers and the world placements it keeps current.
class Library {
public:
    explicit Library(World& w);
    ~Library();
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    // Registers library types and systems; the node also creates the root. Nothing waits for an agent.
    Id open();
    Id root() const { return root_; }
    // Recomputes every element's bounds and world placement, e.g. after loading or joining.
    void update_all();
    // Hit testing over the world placements this library keeps.
    input::Picking& picking() { return *picking_; }
    // Each parent's children in order, and tree-order ranks, kept from Placement and parent changes.
    order::Index& order() { return order_; }
    // Who may write an element's order key when new elements take theirs; any by default.
    order::MayChange may_change = order::any_may_change;
    // How elements carrying a shape type get their bounds; the function returns false while the shape is not here yet.
    using TypeGetter = std::function<TypeId(World&)>;
    using BoundsFn = std::function<bool(World&, Id, Bounds&)>;
    void derive_bounds(TypeGetter shape, BoundsFn fn);

private:
    void publish(std::span<const Change> changes, std::span<const LoggedOp> ops);
    void update_subtree(Id id);
    void bind_types();
    bool is_shape(TypeId t);
    bool update_bounds(Id id);
    bool set_bounds(Id id, const Bounds& b);
    bool size_drawing(Id id);
    bool drop_bounds(Id id);
    void assign_order_key(World& w, Id id);

    World& w_;
    Id root_;
    TypeId t_place_ = kNoType, t_world_ = kNoType, t_bounds_ = kNoType, t_drawing_ = kNoType;
    // Whether this library's systems are the world's, which a second library on it leaves alone.
    bool installed_ = false;
    std::unordered_set<uint64_t> bounds_waiting_;
    // Entities whose bounds are the size their drawing gives.
    std::unordered_set<uint64_t> sized_;
    // Payload arrivals when waiting bounds were last tried.
    uint64_t arrivals_seen_ = 0;
    std::vector<std::pair<TypeGetter, BoundsFn>> bounds_from_;
    order::Index order_;
    std::unique_ptr<input::Picking> picking_;
    bool bulk_ = false;
};

} // namespace board
} // namespace dv

DV_FIELDS(dv::WorldPlacement, pos, rot, scale, layer, order, bmin, bmax)
DV_TAG(dv::board::Presence)
DV_SPARSE(dv::board::Presence)
DV_FIELDS(dv::board::Background, color)
DV_SPARSE(dv::board::Background)
