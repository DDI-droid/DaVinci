#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"

#include "davinci/lib/picking.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/hud.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/render/description.hpp"
#include "davinci/save.hpp"

#include <algorithm>
#include <unordered_set>

namespace dv::board {

namespace {

const char* const kSystems[] = {"dv.order.made", "dv.lifetime", "dv.text.layout", "dv.ink.shape", "dv.video.clock", "dv.text.changed", "dv.derive"};
const char* const kObservers[] = {"dv.parent_gone", "dv.order", "dv.hud.tool", "dv.hud.colour"};

// Deletes a still-orphaned child with its descendants.
void delete_orphan(World& w, Id child) {
    if (!w.alive(child) || w.parent(child)) return;
    std::vector<Id> order{child};
    for (size_t i = 0; i < order.size(); ++i)
        for (Id c : w.kids(order[i])) order.push_back(c);
    for (size_t i = order.size(); i-- > 0;) w.destroy(order[i]);
}

} // namespace

void presence(World& w, Id id) {
    w.add<Presence>(id);
    w.add<save::NotSaved>(id);
    live_sync(w, id, steps_per_second(w));
}

Library::Library(World& w) : w_(w), picking_(std::make_unique<input::Picking>(w, order_)) {}

void Library::bind_types() {
    t_place_ = w_.type<Placement>();
    t_world_ = w_.type<WorldPlacement>();
    t_bounds_ = w_.type<Bounds>();
    t_drawing_ = w_.type<RenderDescription>();
}

void Library::derive_bounds(TypeGetter shape, BoundsFn fn) { bounds_from_.push_back({std::move(shape), std::move(fn)}); }

bool Library::is_shape(TypeId t) {
    return t == t_drawing_ || std::any_of(bounds_from_.begin(), bounds_from_.end(), [&](const auto& b) { return b.first(w_) == t; });
}

// Bounds from the element's first shape; true when changed. A shape not here yet waits.
bool Library::update_bounds(Id id) {
    Store& s = w_.store();
    for (auto& [shape, fn] : bounds_from_) {
        TypeId t = shape(w_);
        if (t >= s.meta.n || !s.has(id, t)) continue;
        Payloads::For look(w_.payloads(), id);
        Bounds b;
        if (!fn(w_, id, b)) return false;
        sized_.erase(id.v);
        return set_bounds(id, b);
    }
    return size_drawing(id);
}

bool Library::set_bounds(Id id, const Bounds& b) {
    Store& s = w_.store();
    const void* cur = s.get(id, t_bounds_);
    if (cur && std::memcmp(cur, &b, sizeof(b)) == 0) return false;
    s.add(id, t_bounds_, &b);
    return true;
}

// A drawing's size gives its bounds while no shape does; they go with it, and those of a drawing without one are left alone.
bool Library::size_drawing(Id id) {
    const RenderDescription* drawing = w_.get<RenderDescription>(id);
    if (drawing && drawing->size.x > 0 && drawing->size.y > 0) {
        sized_.insert(id.v);
        return set_bounds(id, Bounds{{0, 0, 0}, {drawing->size.x, drawing->size.y, 0}});
    }
    return sized_.erase(id.v) && drop_bounds(id);
}

// Derived bounds go once the element carries no shape; true when they went.
bool Library::drop_bounds(Id id) {
    if (sized_.count(id.v)) return false;
    Store& s = w_.store();
    for (auto& [shape, fn] : bounds_from_) {
        TypeId t = shape(w_);
        if (t < s.meta.n && s.has(id, t)) return false;
    }
    if (!s.has(id, t_bounds_)) return false;
    s.remove(id, t_bounds_);
    return true;
}

Vec4 background(World& w) {
    const Id board = machines::own_board(w);
    const Background* b = board ? w.get<Background>(board) : nullptr;
    return b ? b->color : Background{}.color;
}

Id Library::open() {
    register_framework(w_);
    w_.component<WorldPlacement>(Storage::Table, kTypeNoSync | kTypeNoSave);
    w_.component<Presence>(Storage::Sparse);
    w_.component<Background>(Storage::Sparse);
    w_.component<RenderFailure>(Storage::Sparse, kTypeNoSave | kTypeNoCopy);
    w_.component<save::NotSaved>(Storage::Sparse, kTypeNoSave);
    ink::register_types(w_);
    text::register_types(w_);
    image::register_types(w_);
    model::register_types(w_);
    video::register_types(w_);
    life::register_types(w_);
    input::register_types(w_);
    w_.component<hud::Shape>(Storage::Sparse);
    w_.component<hud::ColourChoice>(Storage::Sparse);
    w_.component<hud::ToolChoice>(Storage::Sparse);
    w_.component<hud::Voice>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    input::register_device_types(w_);
    ink_input::register_types(w_);
    wires::register_types(w_);
    bind_types();

    root_ = dv::root(w_);
    if (!root_ && !w_.follows_registry()) {
        root_ = w_.create({}, Root{}, input::Inkable{}, Placement{}, StepRate{});
    }
    if (w_.in_library("dv.lifetime")) return root_;

    w_.on<ParentGone>("dv.parent_gone", [](World& w, Id child, const ParentGone&) { delete_orphan(w, child); });
    w_.on<input::Tap>("dv.hud.tool", [](World& w, Id button, const input::Tap& tap) {
        const auto* choice = w.get<hud::ToolChoice>(button);
        if (!choice || !w.alive(choice->tool) || !w.alive(tap.viewer) || !w.has<ViewState>(tap.viewer) || !machines::in_own_tree(w, tap.viewer)) return;
        for (Id parent = w.parent(button); parent; parent = w.parent(parent)) {
            if (parent == tap.viewer) {
                w.set(tap.viewer, input::ActiveTool{choice->tool});
                return;
            }
            if (w.has<ViewState>(parent)) break;
        }
    });
    w_.on<input::Tap>("dv.hud.colour", [](World& w, Id button, const input::Tap& tap) {
        const auto* choice = w.get<hud::ColourChoice>(button);
        if (!choice || !w.alive(tap.viewer) || !w.has<ViewState>(tap.viewer) || !machines::in_own_tree(w, tap.viewer)) return;
        bool own_view = false;
        for (Id parent = w.parent(button); parent; parent = w.parent(parent)) {
            if (parent == tap.viewer) { own_view = true; break; }
            if (w.has<ViewState>(parent)) break;
        }
        if (!own_view) return;
        const auto* active = w.get<input::ActiveTool>(tap.viewer);
        if (!active || !w.alive(active->tool) || !machines::in_own_tree(w, active->tool)) return;
        const auto* pen = w.get<ink_input::InkTool>(active->tool);
        if (!pen) return;
        ink_input::InkTool updated = *pen;
        updated.brush.color = choice->color;
        w.set(active->tool, updated);
    });
    w_.system("dv.lifetime", [](World& w) {
        uint64_t now = w.board_step();
        w.query<const life::Lifetime>().each([&](Id id, const life::Lifetime& l) {
            if (l.expires_step <= now && machines::in_own_tree(w, id)) w.destroy(id);
        });
    });
    text::install(w_);
    w_.on_add<Placement>("dv.order", [this](World& w, Id id) { assign_order_key(w, id); });
    library_system(w_, "dv.order.made", [this](World& w) {
        const TypeId placement = w.type<Placement>();
        for (const LoggedOp& made : w.step_ops())
            if (made.op.op == Op::Create || (made.op.op == Op::Add && made.op.type == placement)) assign_order_key(w, made.op.id);
    });
    ink::install(w_);
    video::install(w_);
    derive_bounds([](World& w) { return w.type<hud::Shape>(); }, [](World& w, Id id, Bounds& b) {
        const auto* shape = w.get<hud::Shape>(id);
        if (!shape) return false;
        b = Bounds{{0, 0, 0}, {std::max(0.f, shape->size.x), std::max(0.f, shape->size.y), 0}};
        return true;
    });
    derive_bounds([](World& w) { return w.type<ink::Stroke>(); }, ink::bounds);
    derive_bounds([](World& w) { return w.type<ink::Unsettled>(); }, ink::bounds);
    derive_bounds([](World& w) { return w.type<text::Text>(); }, text::bounds);
    derive_bounds([](World& w) { return w.type<image::Image>(); }, image::bounds);
    derive_bounds([](World& w) { return w.type<model::Model>(); }, model::bounds);
    derive_bounds([](World& w) { return w.type<video::Video>(); }, video::bounds);
    ink_input::register_hits(*picking_);
    library_system(w_, "dv.derive", [this, missed = MissedSteps(w_)](World& w) mutable {
        if (missed(w)) update_all();
        else publish(w.step_changes(), w.step_ops());
    });
    installed_ = true;
    Loader::install(w_);
    w_.payloads().load_pushed();
    update_all();
    return root_;
}

Library::~Library() {
    if (!installed_) return;
    for (const char* name : kSystems) w_.remove_system(name);
    for (const char* name : kObservers) w_.remove_observer(name);
    Loader::remove(w_);
}

void Library::update_subtree(Id id) {
    Store& s = w_.store();
    if (t_place_ >= s.meta.n || t_world_ >= s.meta.n) return;
    std::vector<Handle> stack{id};
    while (!stack.empty()) {
        Handle e = stack.back();
        stack.pop_back();
        const Store::Seat seat = s.seat_of(e);
        if (!*seat.place) continue;
        if (auto* local = static_cast<const Placement*>(s.get(seat, t_place_))) {
            Id parent = s.parent(seat);
            WorldPlacement base;
            if (parent)
                if (auto* pw = static_cast<const WorldPlacement*>(s.get(parent, t_world_))) base = *pw;
            WorldPlacement wp = compose(base, *local, static_cast<const Bounds*>(s.get(seat, t_bounds_)));
            auto* cur = static_cast<const WorldPlacement*>(s.get(seat, t_world_));
            if (!cur || std::memcmp(cur, &wp, sizeof(wp)) != 0) {
                std::optional<WorldPlacement> before = cur ? std::optional<WorldPlacement>(*cur) : std::nullopt;
                s.add(e, seat, t_world_, &wp);
                picking_->placed(e, wp, before ? &*before : nullptr, bulk_);
            }
        } else if (s.get(seat, t_world_)) {
            s.remove(e, seat, t_world_);
            picking_->removed(e.id);
        }
        for (Handle c : s.kids(seat)) stack.push_back(c);
    }
}

void Library::update_all() {
    bind_types();
    Store& s = w_.store();
    std::vector<Id> all;
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r) all.push_back(s.tables[ti].ids[r]);
    for (Id id : all) update_bounds(id);
    bulk_ = true;
    for (Id id : all)
        if (!s.parent(id)) update_subtree(id);
    bulk_ = false;
    picking_->rebuilt();
    order_.rebuild(w_);
    order::key_unkeyed(w_, order_, may_change);
    if (w_.payloads().loader) w_.payloads().loader->hand_over();
}

// A new element takes a key above its last sibling before sync sends it, whatever made it: one made between two steps as the next begins, one made in a step at its end.
void Library::assign_order_key(World& w, Id id) {
    const Placement* p = w.alive(id) ? w.get<Placement>(id) : nullptr;
    if (!p || order::key_of(*p) != 0 || w.has<Root>(id) || !may_change(w, id)) return;
    Placement keyed = *p;
    order::set_key(keyed, order::after_last(order_, w.parent(id), id));
    w.set(id, keyed);
    order_.update(w, id);
}

// Recomputes changed bounds, then each changed subtree once from its topmost root.
void Library::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    bind_types();
    Store& s = w_.store();
    std::unordered_set<uint64_t> dirty, shaped, unshaped;
    for (Id id : w_.payloads().reached()) shaped.insert(id.v);
    for (const Change& c : changes) {
        if (c.type == t_place_) order_.update(w_, c.id);
        if (c.type == t_place_ || c.type == t_bounds_) dirty.insert(c.id.v);
        if (is_shape(c.type)) shaped.insert(c.id.v);
    }
    for (const LoggedOp& lo : ops) {
        if (lo.op.op == Op::Destroy) {
            picking_->removed(lo.op.id);
            sized_.erase(lo.op.id.v);
        }
        bool ordered = lo.op.op == Op::Destroy || lo.op.op == Op::Parent || ((lo.op.op == Op::Add || lo.op.op == Op::Remove) && lo.op.type == t_place_);
        if (ordered) order_.update(w_, lo.op.id);
        bool placement = (lo.op.op == Op::Add || lo.op.op == Op::Remove) && lo.op.type == t_place_;
        if (lo.op.op == Op::Parent || lo.op.op == Op::Create || placement) dirty.insert(lo.op.id.v);
        if (lo.op.op == Op::Create || ((lo.op.op == Op::Add || lo.op.op == Op::Remove) && is_shape(lo.op.type))) shaped.insert(lo.op.id.v);
        if (lo.op.op == Op::Remove && lo.op.type != t_drawing_ && is_shape(lo.op.type)) unshaped.insert(lo.op.id.v);
    }
    for (uint64_t v : shaped)
        if (s.alive(Id(v)) && update_bounds(Id(v))) dirty.insert(v);
    for (uint64_t v : unshaped)
        if (s.alive(Id(v)) && drop_bounds(Id(v))) dirty.insert(v);
    std::vector<Id> roots;
    for (uint64_t v : dirty) {
        Id id(v);
        if (!s.alive(id)) continue;
        bool covered = false;
        for (Id a = s.parent(id); a && !covered; a = s.parent(a)) covered = dirty.count(a.v) != 0;
        if (!covered) roots.push_back(id);
    }
    for (Id r : roots) update_subtree(r);
}

} // namespace dv::board
