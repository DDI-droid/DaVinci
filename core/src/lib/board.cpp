#include "davinci/lib/board.hpp"

#include "davinci/save.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace dv {

Vec3 rotate(const Quat& q, const Vec3& v) {
    float tx = 2 * (q.y * v.z - q.z * v.y), ty = 2 * (q.z * v.x - q.x * v.z), tz = 2 * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz), v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

Quat multiply(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// Scale applies per axis before rotation; world bounds are the box around the eight transformed local corners.
WorldPlacement compose(const WorldPlacement& parent, const Placement& local) {
    WorldPlacement out;
    Vec3 scaled{float(local.pos.x) * parent.scale.x, float(local.pos.y) * parent.scale.y, float(local.pos.z) * parent.scale.z};
    Vec3 moved = rotate(parent.rot, scaled);
    out.pos = {parent.pos.x + moved.x, parent.pos.y + moved.y, parent.pos.z + moved.z};
    out.rot = multiply(parent.rot, local.rot);
    out.scale = {parent.scale.x * local.scale.x, parent.scale.y * local.scale.y, parent.scale.z * local.scale.z};
    out.layer = local.layer;
    out.bmin = {INFINITY, INFINITY, INFINITY};
    out.bmax = {-INFINITY, -INFINITY, -INFINITY};
    for (int c = 0; c < 8; ++c) {
        Vec3 v{c & 1 ? local.bmax.x : local.bmin.x, c & 2 ? local.bmax.y : local.bmin.y, c & 4 ? local.bmax.z : local.bmin.z};
        Vec3 r = rotate(out.rot, {v.x * out.scale.x, v.y * out.scale.y, v.z * out.scale.z});
        Vec3d p{out.pos.x + r.x, out.pos.y + r.y, out.pos.z + r.z};
        out.bmin = {std::min(out.bmin.x, p.x), std::min(out.bmin.y, p.y), std::min(out.bmin.z, p.z)};
        out.bmax = {std::max(out.bmax.x, p.x), std::max(out.bmax.y, p.y), std::max(out.bmax.z, p.z)};
    }
    return out;
}

namespace board {

namespace {

const char* const kSystems[] = {"dv.lifetime", "dv.text.layout", "dv.ink.shape", "dv.video.clock", "dv.presence"};
const char* const kObservers[] = {"dv.parent_gone", "dv.ink.recover"};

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

Library::Library(World& w) : w_(w) {}

void Library::bind_types() {
    t_place_ = w_.type<Placement>();
    t_world_ = w_.type<WorldPlacement>();
    t_text_ = w_.type<text::Text>();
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
    w_.on<BoardJoined>("dv.ink.recover", [](World& w, Id, const BoardJoined&) { ink::recover(w); });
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
            if (t && t->laid_out != t->version && authority_of(w, Id(v)).device == w.device()) stale.push_back(Id(v));
        }
        text_dirty_.clear();
        for (Id id : stale)
            if (!text::layout(w, id)) text_dirty_.insert(id.v);
    });
    ink::install(w_);
    video::install(w_);
    ink::recover(w_);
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
            WorldPlacement wp = compose(base, *local);
            void* cur = s.get(e, t_world_);
            if (!cur || std::memcmp(cur, &wp, sizeof(wp)) != 0) s.add(e, t_world_, &wp);
        }
        for (Handle c : s.kids(e)) stack.push_back(c);
    }
}

void Library::update_all() {
    bind_types();
    Store& s = w_.store();
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r)
            if (!s.parent(s.tables[ti].ids[r])) update_subtree(s.tables[ti].ids[r]);
}

// Recomputes only subtrees whose placement or parent changed, each once from its topmost changed root.
void Library::publish(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    bind_types();
    Store& s = w_.store();
    std::unordered_set<uint64_t> dirty;
    for (const Change& c : changes) {
        if (c.type == t_place_) dirty.insert(c.id.v);
        else if (c.type == t_text_) text_dirty_.insert(c.id.v);
    }
    for (const LoggedOp& lo : ops)
        if (lo.op.op == Op::Parent || lo.op.op == Op::Create || (lo.op.op == Op::Add && lo.op.type == t_place_)) dirty.insert(lo.op.id.v);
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
