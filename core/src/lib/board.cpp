#include "davinci/lib/board.hpp"

#include "davinci/lib/picking.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/save.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace dv {

Vec3 rotate(const Quat& q, const Vec3& v) {
    float tx = 2 * (q.y * v.z - q.z * v.y), ty = 2 * (q.z * v.x - q.x * v.z), tz = 2 * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz), v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

Vec3d rotate_double(const Quat& q, const Vec3d& v) {
    double x = q.x, y = q.y, z = q.z, w = q.w;
    double tx = 2 * (y * v.z - z * v.y), ty = 2 * (z * v.x - x * v.z), tz = 2 * (x * v.y - y * v.x);
    return {v.x + w * tx + (y * tz - z * ty), v.y + w * ty + (z * tx - x * tz), v.z + w * tz + (x * ty - y * tx)};
}

Quat multiply(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// Scale applies per axis before rotation; world bounds are the box around the eight transformed local corners.
WorldPlacement compose(const WorldPlacement& parent, const Placement& local, const Bounds* bounds) {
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

namespace {

const char* const kSystems[] = {"dv.lifetime", "dv.text.layout", "dv.ink.shape", "dv.video.clock", "dv.presence", "dv.order"};
const char* const kObservers[] = {"dv.parent_gone"};

// Deletes a still-orphaned child this device owns, with its owned descendants; others' children hear of it from their parent.
void delete_owned(World& w, Id child) {
    if (!w.alive(child) || w.parent(child) || authority_of(w, child).device != w.device()) return;
    std::vector<Id> order{child};
    for (size_t i = 0; i < order.size(); ++i)
        for (Id c : w.kids(order[i]))
            if (authority_of(w, c).device == w.device()) order.push_back(c);
    for (size_t i = order.size(); i-- > 0;) w.destroy(order[i]);
}

// On the board's home: presence whose owner has disconnected is taken back, then deleted, even if its owner returned meanwhile.
void clear_presence(World& w, std::unordered_set<uint64_t>& asked) {
    if (w.device() != kNodeDevice) return;
    std::unordered_map<uint16_t, bool> online;
    w.query<const Connection>().each([&](Id, const Connection& c) { online[c.device] = c.connected; });
    auto away = [&](uint16_t d) {
        auto it = online.find(d);
        return it != online.end() && !it->second;
    };
    std::vector<Id> gone, take;
    w.query<const Presence>().each([&](Id id, const Presence&) {
        uint16_t owner = authority_of(w, id).device;
        if (owner == kNodeDevice && asked.count(id.v)) gone.push_back(id);
        else if (owner != kNodeDevice && away(owner) && asked.insert(id.v).second) take.push_back(id);
    });
    for (Id id : take) w.take(id);
    for (Id id : gone) {
        asked.erase(id.v);
        w.destroy(id);
    }
}

} // namespace

void presence(World& w, Id id) {
    w.add<Presence>(id);
    w.add<save::NotSaved>(id);
    live_sync(w, id, steps_per_second(w));
}

Library::Library(World& w) : w_(w), picking_(std::make_unique<input::Picking>(w)) {}

void Library::bind_types() {
    t_place_ = w_.type<Placement>();
    t_world_ = w_.type<WorldPlacement>();
    t_text_ = w_.type<text::Text>();
    t_bounds_ = w_.type<Bounds>();
}

void Library::derive_bounds(TypeGetter shape, BoundsFn fn) { bounds_from_.push_back({std::move(shape), std::move(fn)}); }

bool Library::is_shape(TypeId t) {
    return std::any_of(bounds_from_.begin(), bounds_from_.end(), [&](const auto& b) { return b.first(w_) == t; });
}

// Bounds from the first shape the element carries; true when they changed. A shape not here yet is tried again next step.
bool Library::update_bounds(Id id) {
    Store& s = w_.store();
    for (auto& [shape, fn] : bounds_from_) {
        TypeId t = shape(w_);
        if (t >= s.meta.n || !s.has(id, t)) continue;
        Bounds b;
        if (!fn(w_, id, b)) {
            bounds_waiting_.insert(id.v);
            return false;
        }
        bounds_waiting_.erase(id.v);
        const void* cur = s.get(id, t_bounds_);
        if (cur && std::memcmp(cur, &b, sizeof(b)) == 0) return false;
        s.add(id, t_bounds_, &b);
        return true;
    }
    return false;
}

Id Library::open() {
    register_framework(w_);
    w_.component<WorldPlacement>(Storage::Table, kTypeNoSync | kTypeNoSave);
    w_.component<Presence>(Storage::Sparse);
    w_.component<save::NotSaved>(Storage::Sparse, kTypeNoSave);
    ink::register_types(w_);
    text::register_types(w_);
    image::register_types(w_);
    model::register_types(w_);
    video::register_types(w_);
    life::register_types(w_);
    input::register_types(w_);
    bind_types();

    root_ = dv::root(w_);
    if (!root_ && !w_.follows_registry()) {
        root_ = w_.create();
        w_.add<Root>(root_);
        w_.set(root_, Placement{});
        w_.set(root_, StepRate{});
    }
    if (w_.has_system("dv.lifetime")) return root_;

    w_.system("dv.presence", [asked = std::make_shared<std::unordered_set<uint64_t>>()](World& w) { clear_presence(w, *asked); });
    w_.on<ParentGone>("dv.parent_gone", [](World& w, Id child, const ParentGone&) { delete_owned(w, child); });
    w_.system("dv.lifetime", [](World& w) {
        uint64_t now = w.board_step();
        w.query<const life::Lifetime>().each([&](Id id, const life::Lifetime& l) {
            if (l.expires_step <= now && authority_of(w, id).device == w.device()) w.destroy(id);
        });
    });
    w_.system("dv.text.layout", [this](World& w) {
        bind_types();
        for (const Change& c : w.step_changes())
            if (c.type == t_text_) text_dirty_.insert(c.id.v);
        const Store& s = w.store();
        for (const LoggedOp& o : w.step_ops())
            if ((o.op.op == Op::Add && o.op.type == t_text_) || (o.op.op == Op::Create && o.op.type < s.tables.n && s.table_has(o.op.type, t_text_)))
                text_dirty_.insert(o.op.id.v);
        std::vector<Id> stale;
        for (uint64_t v : text_dirty_) {
            const text::Text* t = w.get<text::Text>(Id(v));
            if (t && text::needs_layout(*t) && authority_of(w, Id(v)).device == w.device()) stale.push_back(Id(v));
        }
        text_dirty_.clear();
        for (Id id : stale)
            if (!text::layout(w, id)) text_dirty_.insert(id.v);
    });
    w_.system("dv.order", [this](World& w) { assign_order_keys(w); });
    ink::install(w_);
    video::install(w_);
    derive_bounds([](World& w) { return w.type<ink::Stroke>(); }, ink::bounds);
    derive_bounds([](World& w) { return w.type<ink::Unsettled>(); }, ink::bounds);
    derive_bounds([](World& w) { return w.type<text::Text>(); }, text::bounds);
    derive_bounds([](World& w) { return w.type<image::Image>(); }, image::bounds);
    derive_bounds([](World& w) { return w.type<model::Model>(); }, model::bounds);
    picking_->hit_shape([](World& w) { return w.type<ink::Stroke>(); },
                        [](World& w, Id id, Vec2 local, float tolerance) { return input::outline_hit(ink::outline(w, id), local, tolerance); });
    hook_ = w_.on_publish([this](World&, std::span<const Change> c, std::span<const LoggedOp> o) { publish(c, o); });
    update_all();
    return root_;
}

Library::~Library() {
    if (!hook_) return;
    w_.remove_hook(hook_);
    for (const char* name : kSystems) w_.remove_system(name);
    for (const char* name : kObservers) w_.remove_observer(name);
}

void Library::update_subtree(Id id) {
    Store& s = w_.store();
    if (t_place_ >= s.meta.n || t_world_ >= s.meta.n) return;
    std::vector<Handle> stack{s.handle(id)};
    while (!stack.empty()) {
        Handle e = stack.back();
        stack.pop_back();
        if (!s.alive(e)) continue;
        if (auto* local = static_cast<const Placement*>(s.get(e, t_place_))) {
            Id parent = s.parent(e);
            WorldPlacement base;
            if (parent)
                if (auto* pw = static_cast<const WorldPlacement*>(s.get(parent, t_world_))) base = *pw;
            WorldPlacement wp = compose(base, *local, static_cast<const Bounds*>(s.get(e, t_bounds_)));
            auto* cur = static_cast<const WorldPlacement*>(s.get(e, t_world_));
            if (!cur || std::memcmp(cur, &wp, sizeof(wp)) != 0) {
                std::optional<WorldPlacement> before = cur ? std::optional<WorldPlacement>(*cur) : std::nullopt;
                s.add(e, t_world_, &wp);
                picking_->placed(e, wp, before ? &*before : nullptr, bulk_);
            }
        }
        for (Handle c : s.kids(e)) stack.push_back(c);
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
}

// A new element this device may change takes a key above its layer's last, in the order elements were made.
void Library::assign_order_keys(World& w) {
    bind_types();
    for (const LoggedOp& o : w.step_ops())
        if (o.op.op == Op::Create || (o.op.op == Op::Add && o.op.type == t_place_)) unordered_.insert(o.op.id.v);
    std::vector<Id> fresh;
    for (uint64_t v : unordered_) fresh.push_back(Id(v));
    unordered_.clear();
    std::sort(fresh.begin(), fresh.end());
    for (Id id : fresh) {
        const Placement* p = w.alive(id) ? w.get<Placement>(id) : nullptr;
        if (!p || order::key_of(*p) != 0 || !may_change(w, id)) continue;
        Placement keyed = *p;
        order::set_key(keyed, order::after_last(order_, keyed.layer, id));
        w.set(id, keyed);
        order_.update(w, id);
    }
}

// Recomputes bounds whose shape changed, then only subtrees whose placement, bounds or parent changed, each once from its topmost root.
void Library::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    bind_types();
    Store& s = w_.store();
    std::unordered_set<uint64_t> dirty, shaped(bounds_waiting_.begin(), bounds_waiting_.end());
    for (const Change& c : changes) {
        if (c.type == t_place_) order_.update(w_, c.id);
        if (c.type == t_place_ || c.type == t_bounds_) dirty.insert(c.id.v);
        else if (c.type == t_text_) text_dirty_.insert(c.id.v);
        if (is_shape(c.type)) shaped.insert(c.id.v);
    }
    for (const LoggedOp& lo : ops) {
        if (lo.op.op == Op::Destroy) picking_->removed(lo.op.id);
        if (lo.op.op == Op::Destroy || ((lo.op.op == Op::Add || lo.op.op == Op::Remove) && lo.op.type == t_place_)) order_.update(w_, lo.op.id);
        if (lo.op.op == Op::Create || (lo.op.op == Op::Add && lo.op.type == t_place_)) unordered_.insert(lo.op.id.v);
        if (lo.op.op == Op::Parent || lo.op.op == Op::Create || (lo.op.op == Op::Add && lo.op.type == t_place_)) dirty.insert(lo.op.id.v);
        if (lo.op.op == Op::Create || ((lo.op.op == Op::Add || lo.op.op == Op::Remove) && is_shape(lo.op.type))) shaped.insert(lo.op.id.v);
    }
    for (uint64_t v : shaped) {
        if (!s.alive(Id(v))) bounds_waiting_.erase(v);
        else if (update_bounds(Id(v))) dirty.insert(v);
    }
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

} // namespace board
} // namespace dv
