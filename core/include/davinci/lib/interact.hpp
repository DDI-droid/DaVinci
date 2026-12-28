#pragma once
#include <cmath>
#include <optional>
#include <span>

#include "davinci/lib/routing.hpp"

// The input side of interactions: affordances, the hold port, phase events and the built-in recognizers.
namespace dv::input {

enum AxisBits : uint8_t { kAxisX = 1, kAxisY = 2, kAxesXY = kAxisX | kAxisY };

// Where an interaction's response runs: on the holding iPad (built in), or on the node, which writes the result.
enum class RunsOn : uint8_t { Holder, Node };

// Drag moves the element in its parent's space, within limits and on a grid the holder checks.
struct Draggable {
    uint8_t axes = kAxesXY;
    RunsOn runs = RunsOn::Holder;
    uint8_t pad[6] = {};
    Vec2d min{-INFINITY, -INFINITY};
    Vec2d max{INFINITY, INFINITY};
    Vec2d snap;
    Hash128 writes;
};

// On a handle element: dragging it scales the handle's parent about an anchor in the parent's own space.
struct Resizable {
    uint8_t axes = kAxesXY;
    RunsOn runs = RunsOn::Holder;
    uint8_t keep_aspect = 0;
    uint8_t pad = 0;
    Vec2 anchor;
    Vec2 min_scale{0, 0};
    Vec2 max_scale{INFINITY, INFINITY};
    float snap = 0;
    Hash128 writes;
};

// On a handle element: dragging it turns the handle's parent about a pivot in the parent's own space; angles in radians.
struct Rotatable {
    RunsOn runs = RunsOn::Holder;
    uint8_t pad[3] = {};
    Vec2 pivot;
    float min_angle = -INFINITY;
    float max_angle = INFINITY;
    float snap = 0;
    Hash128 writes;
};

// Marks an element the Pencil can draw ink on.
struct Inkable {};

// Marks an element erasers may erase: whole, by an object eraser, or cut, by a partial eraser.
struct Erasable {
    uint8_t whole = 1;
    uint8_t cut = 1;
    uint8_t pad[6] = {};
};

// The object eraser, a component of a ready-made tool element: it deletes Erasable elements whole; radius in points.
struct ObjectEraser {
    float radius = 8;
    uint32_t pad = 0;
    Hash128 writes;
};

// The tool the iPad's Pencil uses now, on the iPad's own viewer element; each tool kind is a component of the tool.
struct ActiveTool {
    Id tool;
};

// An interaction's phase on the element it changes; for resize and rotate, handle is the element held.
struct Interaction {
    GestureKind kind = GestureKind::Drag;
    Stage stage = Stage::Began;
    uint8_t pad[6] = {};
    uint64_t step = 0;
    uint64_t hold = 0;
    Id viewer;
    Id handle;
};

// On an entity a finger drags, resizes or turns, until it lets go: the viewer of that finger's iPad. Agents' code leaves the entity alone meanwhile.
struct Held {
    Id viewer;
};

enum class HoldState : uint8_t { Pending, Granted, Refused, Ended };

// How a hold is claimed, written and ended. The sync layer provides the networked one (stage 2b).
class Holds {
public:
    virtual ~Holds() = default;
    // Claims a hold on element at touch-down, for writes to target's listed components; returns its number.
    virtual uint64_t claim(Id element, Id target, std::span<const TypeId> writes) = 0;
    virtual HoldState state(uint64_t hold) = 0;
    // Writes one held component of the target while the hold is pending or granted; false if it may not.
    virtual bool write(uint64_t hold, TypeId type, const void* value) = 0;
    // The holder is done: the values it wrote stay.
    virtual void end(uint64_t hold) = 0;
    // The holder gives the hold up before or during its use.
    virtual void cancel(uint64_t hold) = 0;
};

// One device and no network: a hold on an element this device may change is granted at once and written directly.
class LocalHolds : public Holds {
public:
    LocalHolds(World& w, std::function<bool(World&, Id)> may_change = {}) : w_(w), may_change_(std::move(may_change)) {}
    uint64_t claim(Id element, Id target, std::span<const TypeId> writes) override;
    HoldState state(uint64_t hold) override;
    bool write(uint64_t hold, TypeId type, const void* value) override;
    void end(uint64_t hold) override;
    void cancel(uint64_t hold) override;

private:
    struct Held {
        Id target;
        std::vector<TypeId> writes;
        HoldState state = HoldState::Pending;
    };
    World& w_;
    std::function<bool(World&, Id)> may_change_;
    std::unordered_map<uint64_t, Held> holds_;
    uint64_t next_ = 1;
};

// The components a hold may write: the affordance's list (board type numbers), or fallback when it is empty.
std::vector<TypeId> held_components(World& w, Hash128 list, TypeId fallback);

// The library's settings for the built-in recognizers, in screen points and nanoseconds.
struct InteractSettings {
    // Longest time from the first tap's start to the second's (Flutter's kDoubleTapTimeout).
    uint64_t double_tap_ns = 300'000'000;
    // Shortest press that is a long press (UIKit's minimumPressDuration).
    uint64_t long_press_ns = 500'000'000;
    // The escape gesture: a finger down within this many points of the left screen edge, swiped this far inward.
    float escape_edge = 24;
    float escape_travel = 72;
};

// Registers the input and interaction types; the library calls it when a board opens.
void register_types(World& w);

// Installs the built-in recognizers on a router: affordances, erasers and ink on the board, navigation, gestures.
void install(Router& router, Holds& holds, InteractSettings settings = {});

// The tool element the viewer's Pencil uses, if it carries component T.
template <class T> const T* active_tool(World& w, Id viewer) {
    const ActiveTool* t = w.get<ActiveTool>(viewer);
    return t && w.alive(t->tool) ? w.get<T>(t->tool) : nullptr;
}

// Whether a source draws with the active tool, given the person's "Pencil only draws" setting.
bool draws_with(const RouterSettings& s, Source source);

// An interaction phase on an entity; a refusal is raised also on one this iPad may not change.
void raise_interaction(Router& r, Id element, GestureKind kind, Stage s, uint64_t hold, Id handle = {});

// A tool used along the Pencil's path on Erasable elements: one hold per element it reaches.
class PathTool : public Recognizer {
public:
    explicit PathTool(Holds& holds) : holds_(holds) {}
    GestureKind kind() const override { return GestureKind::Erase; }
    bool admit(const Input& down) override;
    void event(const Input& in) override;

protected:
    // The active tool's radius in screen points, or a negative value when the active tool is not this kind.
    virtual float tool_radius() = 0;
    // Applies the tool to one element the path reached between two samples; radius is in board units.
    virtual void apply(Id e, const Erasable& er, const Input& from, const Input& to, double radius) = 0;
    // A one-touch hold: its number, or 0 when this machine may not change the entity or the hold was refused (a refusal is raised then).
    uint64_t one_touch(Id e, Hash128 writes);
    Holds& holds_;

private:
    std::optional<PointerId> pointer_;
    Input last_;
};

// Snapping and limits the holder checks while it drags.
Vec2d constrain(const Draggable& d, Vec2d start, Vec2d proposed);
Vec2 constrain(const Resizable& r, Vec2 start, Vec2 proposed);
float constrain(const Rotatable& r, float proposed);
// Where a drag between two board points brings an entity, from where it stood in its parent as the drag began.
Placement dragged(const Draggable& d, const Placement& start, const WorldPlacement& parent, Vec2d from, Vec2d to);

// The rotation about the board's normal of a quaternion, and back.
float angle_of(const Quat& q);
Quat turn(float angle);

} // namespace dv::input

DV_FIELDS(dv::input::Draggable, axes, runs, pad, min, max, snap, writes)
DV_SPARSE(dv::input::Draggable)
DV_FIELDS(dv::input::Resizable, axes, runs, keep_aspect, pad, anchor, min_scale, max_scale, snap, writes)
DV_SPARSE(dv::input::Resizable)
DV_FIELDS(dv::input::Rotatable, runs, pad, pivot, min_angle, max_angle, snap, writes)
DV_SPARSE(dv::input::Rotatable)
DV_TAG(dv::input::Inkable)
DV_SPARSE(dv::input::Inkable)
DV_FIELDS(dv::input::Erasable, whole, cut, pad)
DV_FIELDS(dv::input::ObjectEraser, radius, pad, writes)
DV_SPARSE(dv::input::ObjectEraser)
DV_FIELDS(dv::input::ActiveTool, tool)
DV_SPARSE(dv::input::ActiveTool)
DV_FIELDS(dv::input::Interaction, kind, stage, pad, step, hold, viewer, handle)
DV_LOCAL(dv::input::Interaction)
DV_FIELDS(dv::input::Held, viewer)
DV_SPARSE(dv::input::Held)
