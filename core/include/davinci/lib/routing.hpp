#pragma once
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/lib/picking.hpp"

// Routing on the iPad: capture, hit test, gesture arena, stages, actions and focus, never waiting on the network.
namespace dv::input {

// Gesture kinds the recognizers know: an element asks for some (Gestures) and handles some itself.
enum class GestureKind : uint8_t { Tap, DoubleTap, LongPress, Drag, Resize, Pinch, Rotate, Ink, Navigate, Erase, Escape, Custom };
constexpr uint32_t gesture_bit(GestureKind k) { return 1u << uint8_t(k); }

// Gestures handled by an element itself; All requests its raw input stream.
struct HandlesGestures {
    static constexpr uint32_t All = ~uint32_t(0);
    uint32_t gestures = 0;
};

// The gestures an element asks the built-in recognizers for; each one recognized is raised on it as a Gesture event.
struct Gestures {
    uint32_t kinds = 0;
    uint32_t pad = 0;
};

// Stages of a gesture or an interaction: began, changed, ended, cancelled, or refused before it began.
enum class Stage : uint8_t { Began, Changed, Ended, Cancelled, Refused };

// A recognized gesture on an element. Discrete gestures (taps, long press) arrive as Ended only.
struct Gesture {
    GestureKind kind = GestureKind::Tap;
    Stage stage = Stage::Began;
    uint8_t pointers = 0;
    uint8_t pad = 0;
    uint32_t pad2 = 0;
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
    Vec2d translation;
    float scale = 1;
    float rotation = 0;
};

// Each gesture is raised on its entity as the event of its name: at is where the finger is on the board, step the one on screen, viewer the iPad's.
struct Tap {
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
};

struct DoubleTap {
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
};

// Raised while the finger is still down.
struct LongPress {
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
};

// How far the finger moved since it went down.
struct Drag {
    Stage stage = Stage::Began;
    uint8_t pad[7] = {};
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
    Vec2d translation;
};

// A drag on a Resizable handle whose response runs on the node.
struct Resize {
    Stage stage = Stage::Began;
    uint8_t pad[7] = {};
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
    Vec2d translation;
};

// How many times further apart the two fingers are than when they went down.
struct Pinch {
    Stage stage = Stage::Began;
    uint8_t pad[3] = {};
    float scale = 1;
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
};

// The angle in radians the two fingers turned since they went down; a Rotatable handle whose response runs on the node says only at.
struct Rotate {
    Stage stage = Stage::Began;
    uint8_t pad[3] = {};
    float rotation = 0;
    uint64_t step = 0;
    Id viewer;
    Vec2d at;
};

// Raised on the iPad's viewer once the escape gesture has cancelled every pointer.
struct Escape {
    uint64_t step = 0;
    Id viewer;
};

// The element this iPad's keys and gamepads go to, on the iPad's own viewer element.
struct Focus {
    Id element;
};

enum class Scope : uint8_t { Always, Focused };

// Bindings (a payload of Binding) on an element by priority; a sink consumes them, Focused needs focus in its subtree.
struct ActionContext {
    int32_t priority = 0;
    uint8_t enabled = 1;
    uint8_t sink = 1;
    Scope scope = Scope::Always;
    uint8_t pad = 0;
    Hash128 bindings;
};

// An input becomes an action on the context's element, or with remap_to another input on that element (HUD to app).
struct Binding {
    uint32_t action = 0;
    uint32_t code = 0;
    uint32_t mods = 0;
    Kind kind = Kind::Key;
    Source source = Source::Keyboard;
    Kind remap_kind = Kind::Key;
    uint8_t pad_source = 0;
    Id remap_source; // Optional source part for a remapped input.
    Id remap_to;
    uint32_t remap_code = 0;
    uint32_t pad = 0;
};

enum class ActionPhase : uint8_t { Pressed, Released };

struct Action {
    uint32_t action = 0;
    ActionPhase phase = ActionPhase::Pressed;
    uint8_t pad[3] = {};
    uint64_t step = 0;
    Id viewer;
};

// The screen part of the view's own device that shows this view.
const Screen* screen_for_view(World& w, Id view);
// The board point under a screen point, from the view's camera and this screen's geometry.
Vec2d board_point(const ViewState& view, const Screen& screen, Vec2 point);

// On the node, one per iPad stream: targets what the iPad could not resolve, at the record's step, captured per pointer.
class NodeResolver {
public:
    explicit NodeResolver(Picking& picking, double radius = 0) : picking_(picking), radius_(radius) {}
    // False when no element takes the record or the sending iPad may not change it; resolved records lose kResolve.
    bool resolve(World& w, Input& in);
    // The iPad left: its pointers end.
    void disconnected() { captured_.clear(); }
    // Whether code lets the sending device change the element, re-checked on the node. Default: allowed.
    std::function<bool(World&, Id)> may_change;

private:
    Id find(World& w, const Input& in);
    Picking& picking_;
    double radius_;
    std::map<PointerId, Id> captured_;
};

class Router;

// A gesture recognizer for one element, made when a pointer goes down on it or below it.
class Recognizer {
public:
    virtual ~Recognizer() = default;
    virtual GestureKind kind() const = 0;
    // Whether this pointer joins it; it may already follow other pointers.
    virtual bool admit(const Input& down) = 0;
    // Each record of its pointers while it competes or after it won; predicted samples only preview.
    virtual void event(const Input& in) = 0;
    // The platform clock, once per step, for gestures that end by time.
    virtual void tick(uint64_t) {}
    virtual void won(PointerId) {}
    virtual void lost(PointerId) {}
    // Gesture kinds that must fail before it may win.
    virtual uint32_t waits_for() const { return 0; }
    // Whether winning cancels the raw records of its pointers to the element that receives them.
    virtual bool cancels_raw() const { return true; }
    // Runs alongside the arena instead of competing: it sees every record and never wins or loses.
    virtual bool alongside() const { return false; }

    Handle element;
    Router* router = nullptr;

protected:
    void accept(PointerId pointer);
    void reject(PointerId pointer);
    // Keeps the pointer's arena open past its lift, e.g. waiting for a second tap.
    void hold(PointerId pointer);
    void release(PointerId pointer);
};

// One arena per pointer (Flutter's rules, plus UIKit's wait-for-failure): first to accept or last left wins; lift sweeps.
class Arena {
public:
    void open(PointerId pointer);
    void add(PointerId pointer, Recognizer* r);
    // Members joined; a sole member wins now, and an eager one once nothing it waits for remains.
    void close(PointerId pointer);
    void accept(PointerId pointer, Recognizer* r);
    void reject(PointerId pointer, Recognizer* r);
    void hold(PointerId pointer);
    void release(PointerId pointer);
    // At the lift: resolves in favour of the first member unless held.
    void sweep(PointerId pointer);
    // Every member loses, e.g. when the pointer is cancelled.
    void cancel(PointerId pointer);
    Recognizer* winner(PointerId pointer) const;
    std::vector<Recognizer*> members(PointerId pointer) const;
    bool resolved(PointerId pointer) const;
    bool references(const Recognizer* r) const;
    bool has(PointerId pointer) const { return arenas_.count(pointer) != 0; }
    void erase(PointerId pointer) { arenas_.erase(pointer); }

private:
    struct State {
        std::vector<Recognizer*> members;
        std::vector<Recognizer*> accepted;
        Recognizer* winner = nullptr;
        bool open = true, held = false, swept = false, done = false;
    };
    void try_resolve(PointerId pointer);
    bool blocked(const State& s, const Recognizer* r) const;
    void resolve(PointerId pointer, Recognizer* r);
    std::map<PointerId, State> arenas_;
};

// Where routing may hook in. Intercept sees every record first; unhandled sees what no element or recognizer took.
enum class Hook : uint8_t { Intercept, Unhandled };
enum class Flow : uint8_t { Pass, Stop };

struct RouterSettings {
    // Screen points a pointer moves before a drag is told from a tap (Flutter's kTouchSlop).
    float slop = 18;
    // Screen points around a touch that still hit an element.
    float hit_radius = 4;
    // The person's "Pencil only draws" setting: fingers then do not draw.
    bool pencil_only_draws = true;
};

class Router {
public:
    using Settings = RouterSettings;

    Router(World& w, Picking& picking, Id viewer, Settings settings = {});
    ~Router();
    Router(const Router&) = delete;
    Router& operator=(const Router&) = delete;

    World& world() { return w_; }
    Picking& picking() { return picking_; }
    Id viewer() const { return viewer_; }
    const Settings& settings() const { return settings_; }
    void set_settings(const Settings& s) { settings_ = s; }

    // The board step and zoom on screen now; records fed after this carry the step.
    void on_screen(uint64_t step, double zoom);
    uint64_t screen_step() const { return screen_step_; }
    double zoom() const { return zoom_; }
    // One record, in the order the platform made it. Pointer numbers are unique per contact and never reused.
    void feed(Input in);
    // Once per step, on the records' clock: retries waiting touches, hands overdue ones to the node, times recognizers.
    void tick(uint64_t now_ns);
    // Records whose consumer runs on another device, in order.
    Stream& outgoing() { return out_; }

    // Capture: the pointer's records go to element until it lifts or is released (setPointerCapture).
    void capture(PointerId pointer, Id element);
    void release(PointerId pointer);
    Id captured(PointerId pointer) const;
    // The topmost element hit at the pointer's touch-down.
    std::vector<Id> targets(PointerId pointer) const;

    void focus(Id element);
    Id focused() const;

    using HookFn = std::function<Flow(World&, const Input&)>;
    void hook(Hook at, std::string name, HookFn fn);
    void unhook(const std::string& name);

    // Elements carrying a component get the recognizer the factory makes; names let code replace one.
    using TypeGetter = std::function<TypeId(World&)>;
    using Factory = std::function<std::unique_ptr<Recognizer>(Router&, Handle element)>;
    void recognize(std::string name, TypeGetter component, Factory make);
    void forget(const std::string& name);
    // The escape gesture sees every pointer before anything else, and no element or hook can keep it out.
    void reserve_escape(Factory make);
    // Called by the escape recognizer: every pointer is cancelled everywhere and Escape is raised on the viewer.
    void escape();
    Arena& arena() { return arena_; }

    // Raises an event on the element where its machine runs code: here, or through send_event.
    template <class E> void raise(Id element, const E& e) { raise_raw(element, w_.type<E>(), &e, sizeof(E)); }
    void raise_raw(Id element, TypeId t, const void* data, size_t size);

    // Parts code or other milestones provide; each default suits one device with everything loaded. Whether code lets this device change the element.
    std::function<bool(World&, Id)> may_change;
    // Board streaming: is the detail of this region loaded (M5). Default: yes.
    std::function<bool(const Box2&)> loaded;
    // Events to an element in another machine's tree (the outgoing path, N5). Default: raised here.
    std::function<void(Id, TypeId, const void*, size_t)> send_event;

private:
    // What a press set going, undone when it ends: an action to release, or an input to end on an element.
    struct Release {
        Id element;
        uint32_t action = 0;
        bool is_action = true;
        Input input;
    };
    struct Pointer {
        Input down, last;
        std::vector<Hit> hits;
        std::vector<Id> path;
        Id target;
        Id capture;
        Id raw_to;
        bool raw_cancelled = false;
        bool node_resolves = false;
        bool consumed = false;
        bool escaped = false;
        bool waiting = false;
        uint64_t waited_since = 0;
        std::vector<Input> queued;
        std::vector<Recognizer*> alongside;
        std::vector<Release> releases;
    };
    struct Held {
        Id raw_to;
        Id source;
        std::vector<Release> releases;
    };
    struct Hover {
        std::vector<Id> path;
        Vec2d at;
        uint64_t step = 0;
        Id raw_to;
    };
    struct Entry {
        std::string name;
        TypeGetter component;
        Factory make;
    };

    bool run_hooks(Hook at, const Input& in);
    void feed_escape(const Input& in);
    void route_pointer(const Input& in);
    void pointer_down(const Input& in);
    void outside_arena(std::map<PointerId, Pointer>::iterator it, const Input& in);
    void late_record(const Input& in);
    void start(Pointer& p, const Input& down, Absent absent);
    void pointer_record(Pointer& p, const Input& in);
    void pointer_end(PointerId id, bool cancelled);
    void end_pointer_everywhere(PointerId id, Pointer& p);
    void replay_waiting(PointerId id);
    bool overdue(const Pointer& p, uint64_t now_ns);
    void hand_to_node(PointerId id);
    void join_arena(Pointer& p, const Input& down);
    Recognizer* recognizer_for(const Entry& e, Handle element);
    void deliver_raw(Pointer& p, const Input& in);
    void cancel_raw(Pointer& p);
    void cancel_raw_for_winners();
    bool deliver_to(Id element, Input in);
    void route_hover(const Input& in);
    void route_key(const Input& in);
    void route_focused(const Input& in);
    void route_pencil_gesture(const Input& in);
    void release_held_keys();
    bool apply_actions(const Input& in, const std::vector<Id>& under, std::vector<Release>& releases);
    bool apply_binding(const Binding& b, const Input& in, Id context, std::vector<Release>& releases);
    Id binding_target(const Input& in, std::vector<Hit>& hits, std::vector<Id>& path, Absent absent, bool& unresolved);
    Id handler_target(const std::vector<Id>& path, Source source);
    void play(std::vector<Release>& releases, const Input& in);
    bool context_applies(Id element, const ActionContext& c, const std::vector<Id>& under, bool pointer);
    Id raw_consumer(const std::vector<Id>& path);
    std::vector<Id> path_of(const std::vector<Hit>& hits);
    std::vector<Id> ancestry(Id from);
    bool loaded_at(const Input& in);
    void retire_recognizers();
    double board_units(float points) const { return points / (zoom_ > 0 ? zoom_ : 1); }

    World& w_;
    Picking& picking_;
    Id viewer_;
    Settings settings_;
    uint64_t screen_step_ = 0;
    double zoom_ = 1;
    Stream out_;
    Arena arena_;
    std::map<PointerId, Pointer> pointers_;
    std::map<PointerId, Hover> hover_;
    std::map<std::pair<uint64_t, uint32_t>, Held> held_;
    std::optional<Held> squeeze_;
    std::vector<std::pair<Hook, std::pair<std::string, HookFn>>> hooks_;
    std::vector<Entry> entries_;
    std::unique_ptr<Recognizer> escape_live_;
    std::vector<std::unique_ptr<Recognizer>> live_;
    std::map<std::pair<uint64_t, std::string>, Recognizer*> by_element_;
    std::vector<PointerId> lingering_;
    std::deque<std::pair<PointerId, Id>> ended_;
};

} // namespace dv::input

DV_FIELDS(dv::input::Gestures, kinds, pad)
DV_SPARSE(dv::input::Gestures)
DV_FIELDS(dv::input::HandlesGestures, gestures)
DV_SPARSE(dv::input::HandlesGestures)
DV_FIELDS(dv::input::Gesture, kind, stage, pointers, pad, pad2, step, viewer, at, translation, scale, rotation)
DV_LOCAL(dv::input::Gesture)
DV_FIELDS(dv::input::Tap, step, viewer, at)
DV_LOCAL(dv::input::Tap)
DV_FIELDS(dv::input::DoubleTap, step, viewer, at)
DV_LOCAL(dv::input::DoubleTap)
DV_FIELDS(dv::input::LongPress, step, viewer, at)
DV_LOCAL(dv::input::LongPress)
DV_FIELDS(dv::input::Drag, stage, pad, step, viewer, at, translation)
DV_LOCAL(dv::input::Drag)
DV_FIELDS(dv::input::Resize, stage, pad, step, viewer, at, translation)
DV_LOCAL(dv::input::Resize)
DV_FIELDS(dv::input::Pinch, stage, pad, scale, step, viewer, at)
DV_LOCAL(dv::input::Pinch)
DV_FIELDS(dv::input::Rotate, stage, pad, rotation, step, viewer, at)
DV_LOCAL(dv::input::Rotate)
DV_FIELDS(dv::input::Escape, step, viewer)
DV_LOCAL(dv::input::Escape)
DV_FIELDS(dv::input::Focus, element)
DV_SPARSE(dv::input::Focus)
DV_FIELDS(dv::input::ActionContext, priority, enabled, sink, scope, pad, bindings)
DV_DELIVERY(dv::input::ActionContext, ::dv::Delivery::Pushed, bindings)
DV_SPARSE(dv::input::ActionContext)
DV_FIELDS(dv::input::Binding, action, code, mods, kind, source, remap_kind, pad_source, remap_source, remap_to, remap_code, pad)
DV_FIELDS(dv::input::Action, action, phase, pad, step, viewer)
DV_LOCAL(dv::input::Action)
