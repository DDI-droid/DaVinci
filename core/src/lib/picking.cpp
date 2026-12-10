#include "davinci/lib/picking.hpp"

#include "davinci/render/renderer.hpp"

#include <algorithm>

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

} // namespace

bool in_front(const WorldPlacement& a, Id ia, const WorldPlacement& b, Id ib, const order::Index& order) {
    return render::drawn_before(render::draw_key(b, ib, order), render::draw_key(a, ia, order));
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
void Picking::index_with_history(Handle h, const WorldPlacement& now) {
    Box2 box = box_of(now);
    auto it = past_.find(h.id.v);
    if (it != past_.end())
        for (const Past& p : it->second)
            if (p.existed) box = join(box, box_of(p.before));
    index_.place(h, box);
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
        Handle h = w_.handle(id);
        if (const WorldPlacement* wp = w_.alive(h) ? w_.get<WorldPlacement>(h) : nullptr) index_with_history(h, *wp);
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
    index_with_history(h, now);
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
        const WorldPlacement* wp = then(h, step, absent);
        if (wp && box_of(*wp).overlaps(box)) f(h, *wp);
    });
}

bool Picking::tested(Id id, const InputRules& rules, Vec2 local, float tolerance) {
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
        return fn(w_, id, local, tolerance) != Shape::Miss;
    }
    return true;
}

// Other iPads can draw over an element but not change it: without rules code set, one this iPad may not change passes.
const std::vector<Hit>& Picking::at(Vec2d p, uint64_t step, Source source, double radius, Absent absent, const MayChange& may_change) {
    found_.clear();
    candidates(Box2::around(p, radius), step, absent, [&](Handle h, const WorldPlacement& wp) {
        const InputRules* r = w_.get<InputRules>(h);
        InputRules rules = r ? *r : InputRules{};
        if (!r && may_change && !may_change(w_, h.id)) rules.through = Through::Pass;
        if (!(rules.accepts & bit(source)) || rules.through == Through::Ignore) return;
        Vec2 local = to_local(wp, p);
        if (tested(h.id, rules, local, float(radius) / largest(wp.scale))) found_.push_back({{h, local, rules.hit}, wp, rules.through});
    });
    std::sort(found_.begin(), found_.end(), [&](const Found& a, const Found& b) {
        return in_front(a.wp, a.hit.element.id, b.wp, b.hit.element.id, draw_order_);
    });
    hits_.clear();
    for (const Found& f : found_) {
        hits_.push_back(f.hit);
        if (f.through == Through::Stop) break;
    }
    return hits_;
}

// Sampled along the segment at the radius's spacing, from one index query around the whole segment.
const std::vector<Handle>& Picking::touching(Vec2d a, Vec2d b, uint64_t step, double radius) {
    touched_.clear();
    Box2 span{{std::min(a.x, b.x) - radius, std::min(a.y, b.y) - radius}, {std::max(a.x, b.x) + radius, std::max(a.y, b.y) + radius}};
    double length = std::hypot(b.x - a.x, b.y - a.y);
    int samples = 1 + int(length / std::max(radius, kTinyRadius));
    candidates(span, step, Absent::Skip, [&](Handle h, const WorldPlacement& wp) {
        const InputRules* r = w_.get<InputRules>(h);
        InputRules rules = r ? *r : InputRules{};
        float tolerance = float(radius) / largest(wp.scale);
        for (int i = 0; i <= samples; ++i) {
            double t = double(i) / samples;
            Vec2 local = to_local(wp, {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t});
            if (tested(h.id, rules, local, tolerance)) {
                touched_.push_back(h);
                return;
            }
        }
    });
    return touched_;
}

} // namespace dv::input
