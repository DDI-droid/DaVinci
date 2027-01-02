#include "davinci/lib/picking.hpp"
#include "davinci/lib/hud.hpp"

#include "davinci/render/renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dv::input {

namespace {

Quat conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

Box2 box_of(const WorldPlacement& wp) { return {{wp.bmin.x, wp.bmin.y}, {wp.bmax.x, wp.bmax.y}}; }

Box2 join(const Box2& a, const Box2& b) {
    return {{std::min(a.min.x, b.min.x), std::min(a.min.y, b.min.y)}, {std::max(a.max.x, b.max.x), std::max(a.max.y, b.max.y)}};
}

// The smallest sampling step along an eraser's path, so a zero radius still ends.
constexpr double kTinyRadius = 1e-6;

float largest(const Vec3& v) { return std::max({std::fabs(v.x), std::fabs(v.y), std::numeric_limits<float>::min()}); }

template <class PointAt> Shape outline_hit_by(size_t count, PointAt point_at, Vec2 p, float tolerance) {
    if (!count) return Shape::Unknown;
    bool inside = false;
    float near = tolerance * tolerance;
    Vec2 a = point_at(count - 1);
    for (size_t i = 0; i < count; ++i) {
        Vec2 b = point_at(i);
        if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)) return Shape::Miss;
        if ((b.y > p.y) != (a.y > p.y) && p.x < (a.x - b.x) * (p.y - b.y) / (a.y - b.y) + b.x) inside = !inside;
        float dx = b.x - a.x, dy = b.y - a.y, len = dx * dx + dy * dy;
        float t = len > 0 ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len, 0.f, 1.f) : 0;
        float ex = a.x + t * dx - p.x, ey = a.y + t * dy - p.y;
        if (ex * ex + ey * ey <= near) return Shape::Hit;
        a = b;
    }
    return inside ? Shape::Hit : Shape::Miss;
}

} // namespace

bool in_front(const WorldPlacement& a, Id ia, const WorldPlacement& b, Id ib, const order::Index& order) {
    return render::drawn_before(render::draw_key(b, ib, order), render::draw_key(a, ia, order));
}

Vec2 to_local(const WorldPlacement& wp, Vec2d p) {
    Vec3 r = rotate(conjugate(wp.rot), {float(p.x - wp.pos.x), float(p.y - wp.pos.y), 0});
    return {wp.scale.x != 0 ? r.x / wp.scale.x : 0, wp.scale.y != 0 ? r.y / wp.scale.y : 0};
}

Shape outline_hit(std::span<const Vec2> outline, Vec2 p, float tolerance) {
    return outline_hit_by(outline.size(), [&](size_t i) { return outline[i]; }, p, tolerance);
}

void Picking::hit_shape(TypeGetter shape, ShapeFn fn) { shapes_.push_back({std::move(shape), std::move(fn)}); }
void Picking::alpha_of(TypeGetter shape, AlphaFn fn) { alphas_.push_back({std::move(shape), std::move(fn)}); }

// Read once per board step, so placing many elements does not read the root each time.
uint64_t Picking::history_steps() {
    uint64_t now = w_.board_step();
    if (keep_read_at_ != now) {
        const HitHistory* h = root_setting<HitHistory>(w_);
        keep_ = h ? h->steps : kDefaultHitHistorySteps;
        keep_read_at_ = now;
    }
    return keep_;
}

// An element is indexed by the box around its placement now and every one it had within the history.
void Picking::index_with_history(Handle h, const WorldPlacement& now, bool bulk) {
    Box2 box = box_of(now);
    auto it = past_.find(h.id.v);
    if (it != past_.end())
        for (const Past& p : it->second)
            if (p.existed) box = join(box, box_of(p.before));
    index_.place(h, box, bulk);
}

void Picking::forget_old() {
    uint64_t now = w_.board_step(), keep = history_steps();
    while (!order_.empty() && order_.front().first + keep < now) {
        Id id = order_.front().second;
        order_.pop_front();
        auto it = past_.find(id.v);
        if (it == past_.end()) continue;
        it->second.erase(it->second.begin());
        if (it->second.empty()) past_.erase(it);
        if (const WorldPlacement* wp = w_.alive(id) ? w_.get<WorldPlacement>(id) : nullptr) index_with_history(id, *wp);
    }
}

void Picking::placed(Handle h, const WorldPlacement& now, const WorldPlacement* before, bool bulk) {
    if (!bulk && history_steps()) {
        Past p;
        p.changed = w_.board_step();
        p.existed = before != nullptr;
        if (before) p.before = *before;
        past_[h.id.v].push_back(p);
        order_.push_back({p.changed, h.id});
    }
    index_with_history(h, now, bulk);
    forget_old();
}

void Picking::removed(Id id) { index_.remove(id); }

void Picking::rebuilt() { index_.rebuild(); }

// The placement an element had at step: the first change after it tells what came before; none if it was not here.
const WorldPlacement* Picking::then(Handle h, uint64_t step, Absent absent) {
    const WorldPlacement* now = w_.get<WorldPlacement>(h);
    auto it = past_.find(h.id.v);
    if (it == past_.end()) return now;
    const std::vector<Past>& v = it->second;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].changed <= step) continue;
        if (v[i].existed) return &v[i].before;
        if (absent == Absent::Skip) return nullptr;
        return i + 1 < v.size() ? &v[i + 1].before : now;
    }
    return now;
}

// f(Handle, placement at step) for each element whose box at that step overlaps box.
template <class F> void Picking::candidates(const Box2& box, uint64_t step, Absent absent, F&& f) {
    forget_old();
    index_.query(box, [&](Handle h) {
        if (!w_.alive(h)) return;
        for (Id parent = h; parent; parent = w_.parent(parent))
            if (w_.has<ViewState>(parent)) return;
        const WorldPlacement* wp = then(h, step, absent);
        if (wp && box_of(*wp).overlaps(box)) f(h, *wp);
    });
}

Shape Picking::tested(Id id, const HitShape& shape, Vec2 local, float tolerance) {
    const Bounds* b = w_.get<Bounds>(id);
    if (!b || !(b->min.x <= b->max.x && b->min.y <= b->max.y)) return Shape::Miss;
    bool in_box = local.x >= b->min.x - tolerance && local.x <= b->max.x + tolerance && local.y >= b->min.y - tolerance &&
                  local.y <= b->max.y + tolerance;
    if (!in_box) return Shape::Miss;
    if (shape.kind == HitShapeKind::Box) return Shape::Hit;
    if (shape.kind == HitShapeKind::OpaquePixels) {
        const Store& s = w_.store();
        for (auto& [type, fn] : alphas_) {
            TypeId t = type(w_);
            if (t >= s.meta.n || !s.has(id, t)) continue;
            float alpha = fn(w_, id, local);
            if (alpha < 0) return Shape::Unknown;
            return alpha >= shape.threshold ? Shape::Hit : Shape::Miss;
        }
        return Shape::Unknown;
    }
    if (shape.kind == HitShapeKind::Custom) {
        const PayloadBytes* bytes = shape.shape ? w_.payloads().held(shape.shape, w_.step_number()) : nullptr;
        if (!bytes) return Shape::Unknown;
        if (bytes->empty() || bytes->size() % sizeof(Vec2)) return Shape::Miss;
        size_t count = bytes->size() / sizeof(Vec2);
        return outline_hit_by(count, [&](size_t i) {
            Vec2 point;
            std::memcpy(&point, bytes->data() + i * sizeof(Vec2), sizeof(point));
            return point;
        }, local, tolerance);
    }
    const Store& s = w_.store();
    for (auto& [type, fn] : shapes_) {
        TypeId t = type(w_);
        if (t >= s.meta.n || !s.has(id, t)) continue;
        return fn(w_, id, local, tolerance);
    }
    return Shape::Hit;
}

const std::vector<Hit>& Picking::at(Vec2d p, uint64_t step, Source source, double radius, Absent absent) {
    hits_.clear();
    if (!(kPointerSources & bit(source))) return hits_;
    Found top{};
    bool have_top = false;
    candidates(Box2::around(p, radius), step, absent, [&](Handle h, const WorldPlacement& wp) {
        const HitShape* hit_shape = w_.get<HitShape>(h);
        HitShape fallback;
        const HitShape& shape = hit_shape ? *hit_shape : fallback;
        Vec2 local = to_local(wp, p);
        Shape result = tested(h.id, shape, local, float(radius) / largest(wp.scale));
        if (result == Shape::Miss) return;
        Found candidate{{h, local, shape.kind, result}, wp};
        if (!have_top || in_front(candidate.wp, candidate.hit.element.id, top.wp, top.hit.element.id, draw_order_)) {
            top = candidate;
            have_top = true;
        }
    });
    if (have_top) hits_.push_back(top.hit);
    return hits_;
}

const std::vector<Hit>& Picking::at_screen(Id view, Vec2 p, Source source, float radius) {
    hits_.clear();
    if (!(kPointerSources & bit(source)) || !w_.alive(view) || !w_.has<ViewState>(view)) return hits_;
    Found top{};
    bool have_top = false;
    std::vector<Id> pending;
    for (Id child : w_.kids(view)) pending.push_back(child);
    while (!pending.empty()) {
        Id id = pending.back();
        pending.pop_back();
        if (w_.has<ViewState>(id)) continue;
        for (Id child : w_.kids(id)) pending.push_back(child);
        std::optional<WorldPlacement> screen = hud::screen_placement(w_, view, id);
        if (!screen) continue;
        const WorldPlacement& placement = *screen;
        const HitShape* hit_shape = w_.get<HitShape>(id);
        HitShape fallback;
        const HitShape& shape = hit_shape ? *hit_shape : fallback;
        Vec2 local = to_local(placement, {p.x, p.y});
        Shape result = tested(id, shape, local, radius / largest(placement.scale));
        if (result == Shape::Miss) continue;
        Found candidate{{id, local, shape.kind, result}, placement};
        if (!have_top || in_front(candidate.wp, id, top.wp, top.hit.element.id, draw_order_)) {
            top = candidate;
            have_top = true;
        }
    }
    if (have_top) hits_.push_back(top.hit);
    return hits_;
}

// Sampled along the segment at the radius's spacing, from one index query around the whole segment.
const std::vector<Handle>& Picking::touching(Vec2d a, Vec2d b, uint64_t step, double radius) {
    touched_.clear();
    Box2 span{{std::min(a.x, b.x) - radius, std::min(a.y, b.y) - radius}, {std::max(a.x, b.x) + radius, std::max(a.y, b.y) + radius}};
    double length = std::hypot(b.x - a.x, b.y - a.y);
    int samples = 1 + int(length / std::max(radius, kTinyRadius));
    candidates(span, step, Absent::Skip, [&](Handle h, const WorldPlacement& wp) {
        const HitShape* hit_shape = w_.get<HitShape>(h);
        HitShape fallback;
        const HitShape& shape = hit_shape ? *hit_shape : fallback;
        float tolerance = float(radius) / largest(wp.scale);
        for (int i = 0; i <= samples; ++i) {
            double t = double(i) / samples;
            Vec2 local = to_local(wp, {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t});
            if (tested(h.id, shape, local, tolerance) == Shape::Hit) {
                touched_.push_back(h);
                return;
            }
        }
    });
    return touched_;
}

} // namespace dv::input
