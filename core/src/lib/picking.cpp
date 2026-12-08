#include "davinci/lib/picking.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace dv::input {

namespace {

Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

Box2 box_of(const WorldPlacement& wp) { return {{wp.bmin.x, wp.bmin.y}, {wp.bmax.x, wp.bmax.y}}; }

float largest(const Vec3& v) { return std::max({std::fabs(v.x), std::fabs(v.y), std::numeric_limits<float>::min()}); }

struct Candidate {
    Handle h;
    WorldPlacement wp;
};

} // namespace

bool in_front(const WorldPlacement& a, uint32_t depth_a, Id ia, const WorldPlacement& b, uint32_t depth_b, Id ib) {
    if (a.layer != b.layer) return a.layer > b.layer;
    if (depth_a != depth_b) return depth_a > depth_b;
    return ia > ib;
}

Vec2 to_local(const WorldPlacement& wp, Vec2d p) {
    Vec3 r = rotate(conjugate(wp.rot), {float(p.x - wp.pos.x), float(p.y - wp.pos.y), 0});
    return {wp.scale.x != 0 ? r.x / wp.scale.x : 0, wp.scale.y != 0 ? r.y / wp.scale.y : 0};
}

Shape outline_hit(std::span<const Vec2> outline, Vec2 p, float tolerance) {
    if (outline.empty()) return Shape::Unknown;
    bool inside = false;
    float near = tolerance * tolerance;
    for (size_t i = 0, j = outline.size() - 1; i < outline.size(); j = i++) {
        Vec2 a = outline[j], b = outline[i];
        if ((b.y > p.y) != (a.y > p.y) && p.x < (a.x - b.x) * (p.y - b.y) / (a.y - b.y) + b.x) inside = !inside;
        float dx = b.x - a.x, dy = b.y - a.y, len = dx * dx + dy * dy;
        float t = len > 0 ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len, 0.f, 1.f) : 0;
        float ex = a.x + t * dx - p.x, ey = a.y + t * dy - p.y;
        if (ex * ex + ey * ey <= near) return Shape::Hit;
    }
    return inside ? Shape::Hit : Shape::Miss;
}

void Picking::hit_shape(TypeGetter shape, ShapeFn fn) { shapes_.push_back({std::move(shape), std::move(fn)}); }
void Picking::alpha_of(TypeGetter shape, AlphaFn fn) { alphas_.push_back({std::move(shape), std::move(fn)}); }

uint64_t Picking::kept_steps() {
    const HitHistory* h = root_setting<HitHistory>(w_);
    return h ? h->steps : kDefaultHitHistorySteps;
}

void Picking::forget_old() {
    uint64_t now = w_.board_step(), keep = kept_steps();
    while (!history_.empty() && history_.front().changed + keep < now) history_.pop_front();
}

void Picking::placed(Handle h, const WorldPlacement& now, const WorldPlacement* before, bool bulk) {
    index_.place(h, box_of(now));
    if (bulk || !kept_steps()) return;
    Earlier e;
    e.changed = w_.board_step();
    e.id = h.id;
    e.existed = before != nullptr;
    if (before) e.before = *before;
    history_.push_back(e);
    forget_old();
}

void Picking::removed(Id id) { index_.remove(id); }

void Picking::rebuilt() { index_.rebuild(); }

uint32_t Picking::depth(Id id) const {
    uint32_t d = 0;
    for (Id p = w_.parent(id); p; p = w_.parent(p)) ++d;
    return d;
}

// f(Handle, placement at step) for each element whose box at that step overlaps box.
template <class F> void Picking::candidates(const Box2& box, uint64_t step, F&& f) {
    forget_old();
    std::unordered_map<uint64_t, const Earlier*> then;
    for (auto it = history_.rbegin(); it != history_.rend() && it->changed > step; ++it) then[it->id.v] = &*it;
    std::unordered_set<uint64_t> seen;
    index_.query(box, [&](Handle h) {
        if (!w_.alive(h)) return;
        seen.insert(h.id.v);
        auto it = then.find(h.id.v);
        if (it == then.end()) {
            if (const WorldPlacement* wp = w_.get<WorldPlacement>(h)) f(h, *wp);
            return;
        }
        if (it->second->existed && box_of(it->second->before).overlaps(box)) f(h, it->second->before);
    });
    for (auto& [v, e] : then) {
        if (seen.count(v) || !e->existed || !box_of(e->before).overlaps(box)) continue;
        Handle h = w_.handle(Id(v));
        if (w_.alive(h)) f(h, e->before);
    }
}

bool Picking::tested(Id id, const WorldPlacement&, const InputRules& rules, Vec2 local, float tolerance) {
    const Bounds* b = w_.get<Bounds>(id);
    if (!b || !(b->min.x <= b->max.x && b->min.y <= b->max.y)) return false;
    bool in_box = local.x >= b->min.x - tolerance && local.x <= b->max.x + tolerance && local.y >= b->min.y - tolerance &&
                  local.y <= b->max.y + tolerance;
    if (!in_box || rules.hit == HitMode::Box || rules.hit == HitMode::Node) return in_box;
    const Store& s = w_.store();
    if (rules.hit == HitMode::Alpha) {
        for (auto& [type, fn] : alphas_) {
            TypeId t = type(w_);
            if (t >= s.meta.n || !s.has(id, t)) continue;
            float a = fn(w_, id, local);
            return a < 0 || a >= rules.alpha;
        }
        return true;
    }
    for (auto& [type, fn] : shapes_) {
        TypeId t = type(w_);
        if (t >= s.meta.n || !s.has(id, t)) continue;
        Shape r = fn(w_, id, local, tolerance);
        return r != Shape::Miss;
    }
    return true;
}

std::vector<Hit> Picking::at(Vec2d p, uint64_t step, Source source, double radius) {
    struct Found {
        Hit hit;
        WorldPlacement wp;
        uint32_t depth;
        Through through;
    };
    std::vector<Found> found;
    candidates(Box2::around(p, radius), step, [&](Handle h, const WorldPlacement& wp) {
        const InputRules* r = w_.get<InputRules>(h);
        InputRules rules = r ? *r : InputRules{};
        if (!(rules.accepts & bit(source)) || rules.through == Through::Ignore) return;
        Vec2 local = to_local(wp, p);
        float tolerance = float(radius) / largest(wp.scale);
        if (!tested(h.id, wp, rules, local, tolerance)) return;
        found.push_back({{h, local, rules.hit}, wp, depth(h.id), rules.through});
    });
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
        return in_front(a.wp, a.depth, a.hit.element.id, b.wp, b.depth, b.hit.element.id);
    });
    std::vector<Hit> out;
    for (const Found& f : found) {
        out.push_back(f.hit);
        if (f.through == Through::Stop) break;
    }
    return out;
}

std::vector<Handle> Picking::touching(Vec2d p, uint64_t step, double radius) {
    std::vector<Handle> out;
    candidates(Box2::around(p, radius), step, [&](Handle h, const WorldPlacement& wp) {
        const InputRules* r = w_.get<InputRules>(h);
        InputRules rules = r ? *r : InputRules{};
        if (tested(h.id, wp, rules, to_local(wp, p), float(radius) / largest(wp.scale))) out.push_back(h);
    });
    return out;
}

std::optional<WorldPlacement> Picking::placement_at(Handle h, uint64_t step) {
    forget_old();
    for (const Earlier& e : history_)
        if (e.changed > step && e.id == h.id) return e.existed ? std::optional<WorldPlacement>(e.before) : std::nullopt;
    const WorldPlacement* wp = w_.get<WorldPlacement>(h);
    return wp ? std::optional<WorldPlacement>(*wp) : std::nullopt;
}

} // namespace dv::input
