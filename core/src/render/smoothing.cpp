#include "smoothing.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "davinci/framework.hpp"
#include "davinci/lib/tree_sync.hpp"

namespace dv::render {

namespace {

// From a step's arrival until its places are drawn, in steps: one, and a half for the frame that is late to see it at 120 a second.
constexpr double kDelaySteps = 1.5;
// The part of each step's lateness by which the clock follows the network.
constexpr double kPull = 0.1;
// The shortest way between two places, in steps.
constexpr double kLeastSteps = 0.5;

Quat between(const Quat& a, const Quat& b, float t) {
    const float shorter = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -1.f : 1.f;
    const Quat q{std::lerp(a.x, shorter * b.x, t), std::lerp(a.y, shorter * b.y, t), std::lerp(a.z, shorter * b.z, t), std::lerp(a.w, shorter * b.w, t)};
    const float length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / length, q.y / length, q.z / length, q.w / length};
}

void put_between(Placement& out, const Placement& a, const Placement& b, double t) {
    const float part = float(t);
    out.pos = {std::lerp(a.pos.x, b.pos.x, t), std::lerp(a.pos.y, b.pos.y, t), std::lerp(a.pos.z, b.pos.z, t)};
    out.rot = between(a.rot, b.rot, part);
    out.scale = {std::lerp(a.scale.x, b.scale.x, part), std::lerp(a.scale.y, b.scale.y, part), std::lerp(a.scale.z, b.scale.z, part)};
}

// The place inside a parent that compose() puts at this place on the board.
Placement inside(const WorldPlacement& parent, const WorldPlacement& at) {
    const auto unscaled = [](auto v, float scale) { return scale ? v / scale : 0; };
    const Quat back{-parent.rot.x, -parent.rot.y, -parent.rot.z, parent.rot.w};
    const Vec3d from = rotate_double(back, {at.pos.x - parent.pos.x, at.pos.y - parent.pos.y, at.pos.z - parent.pos.z});
    Placement p;
    p.pos = {unscaled(from.x, parent.scale.x), unscaled(from.y, parent.scale.y), unscaled(from.z, parent.scale.z)};
    p.rot = multiply(back, at.rot);
    p.scale = {unscaled(at.scale.x, parent.scale.x), unscaled(at.scale.y, parent.scale.y), unscaled(at.scale.z, parent.scale.z)};
    return p;
}

bool on_its_way(const Smoothing::Moving& m) { return m.came || m.count > 1; }

// The newest place is due then, or a little after the one before; a way that has ended goes on from where the last frame drew it. The same place again is no news.
void add_place(Smoothing::Moving& m, const Placement& newest, double start, double due) {
    Smoothing::Due& last = m.way[m.count - 1];
    if (std::memcmp(&last.at, &newest, sizeof(Placement)) == 0) return;
    last.time = std::max(last.time, start);
    due = std::max(due, last.time + kLeastSteps);
    if (m.count == Smoothing::kWay) --m.count;
    m.way[m.count++] = {newest, due};
}

void pass_places(Smoothing::Moving& m, double now) {
    while (m.count > 1 && m.way[1].time <= now) {
        std::move(m.way.begin() + 1, m.way.begin() + m.count, m.way.begin());
        --m.count;
    }
}

} // namespace

// Before dv.derive the world placements are still those of the last frame.
Smoothing::Smoothing(World& w, std::string system) : w_(w), system_(std::move(system)), step_(w.board_step()), time_(double(step_)) {
    w_.system_before("dv.derive", system_, [this](World&) { follow(); });
}

Smoothing::~Smoothing() { w_.remove_system(system_); }

Smoothing::Moving* Smoothing::find(Id id) {
    const auto at = index_.find(id.v);
    return at == index_.end() ? nullptr : &moving_[at->second];
}

const WorldPlacement* Smoothing::drawn(Id id) const {
    const auto at = index_.find(id.v);
    return at == index_.end() ? w_.get<WorldPlacement>(id) : &moving_[at->second].drawn;
}

// Where an entity was drawn, or would have been: one made in this step has no place on the board yet.
WorldPlacement Smoothing::place_of(Id id) const {
    if (const WorldPlacement* at = drawn(id)) return *at;
    const Placement* own = w_.get<Placement>(id);
    return own ? compose(place_of(w_.parent(id)), *own) : WorldPlacement{};
}

uint64_t Smoothing::step() const {
    if (moving_.empty()) return w_.board_step();
    return uint64_t(std::clamp(std::round(now_ - ahead_), 0.0, double(std::min(step_, w_.board_step()))));
}

void Smoothing::follow() {
    const TypeId placement = w_.type<Placement>();
    for (const Change& c : w_.step_changes())
        if (c.type == placement) changed(c.id, c.author, false);
    for (const LoggedOp& o : w_.step_ops()) {
        if (o.op.op == Op::Parent) changed(o.op.id, o.author, true);
        const bool component = o.op.op == Op::Add || o.op.op == Op::Remove;
        if (component && o.op.type != placement) continue;
        if (find(o.op.id) || find(w_.parent(o.op.id))) list_again_ = true;
    }
}

// Another machine's change sends an entity on its way from where it is drawn; this machine's own is drawn at once.
void Smoothing::changed(Id id, Author author, bool new_parent) {
    Moving* m = find(id);
    if (author.agent != sync::kSyncAgent) {
        if (m) {
            m->count = 0;
            m->came = false;
        }
        return;
    }
    const WorldPlacement* last = drawn(id);
    if (!last) return;
    if (!m || !m->count || new_parent) {
        const Placement from = inside(place_of(w_.parent(id)), *last);
        if (!m) {
            index_.emplace(id.v, uint32_t(moving_.size()));
            m = &moving_.emplace_back(Moving{id, *last});
            list_again_ = true;
        }
        m->way[0] = {from, 0};
        m->count = 1;
    }
    m->came = true;
}

// The clock follows the newest step that anything came with, so that a step is due the delay after it is usually seen.
void Smoothing::keep_time() {
    const uint64_t newest = std::max(w_.board_step(), w_.live_step());
    if (newest == step_) return;
    const double late = now_ + kDelaySteps - ahead_ - double(newest);
    ahead_ += std::abs(late) < kDelaySteps ? late * kPull : late;
    step_ = newest;
    timed_ = true;
}

// When the step is due that an entity's newest place came with.
double Smoothing::due(Id id) {
    const LiveSync* live = w_.get<LiveSync>(id);
    const bool came_live = live && sync::live_type(w_.store(), lists_.get(w_, live->types), w_.type<Placement>());
    return ahead_ + double(came_live ? w_.live_step() : w_.board_step());
}

void Smoothing::show_at(double seconds) {
    const double before = now_;
    now_ += (seconds - std::exchange(seconds_, seconds)) * double(steps_per_second(w_));
    const double start = std::max(before, now_ - 1);
    keep_time();
    // It stands rather than go back while the clock settles after a step that came late.
    const double time = timed_ ? std::clamp(now_ - ahead_, 0.0, double(step_)) : double(step_);
    if (time > time_ || time <= time_ - kDelaySteps) time_ = time;
    const bool listed = std::exchange(list_again_, false);
    if (listed) list_again();
    size_t going = 0;
    for (Moving& m : moving_) {
        const Placement* newest = w_.get<Placement>(m.id);
        if (!newest) continue;
        if (std::exchange(m.came, false)) add_place(m, *newest, start, due(m.id));
        pass_places(m, now_);
        Placement at = *newest;
        if (m.count > 1) {
            put_between(at, m.way[0].at, m.way[1].at, (now_ - m.way[0].time) / (m.way[1].time - m.way[0].time));
            ++going;
        }
        const WorldPlacement* parent = m.above == kNone ? w_.get<WorldPlacement>(w_.parent(m.id)) : &moving_[m.above].drawn;
        m.drawn = compose(parent ? *parent : WorldPlacement{}, at, w_.get<Bounds>(m.id));
    }
    if (listed) listed_ = going;
    if (!moving_.empty() && 2 * going <= listed_) list_again_ = true;
}

// Lists what is on its way with all that is under it, each after its parent, and leaves out what has arrived.
void Smoothing::list_again() {
    const std::vector<Moving> old = std::exchange(moving_, {});
    const std::unordered_map<uint64_t, uint32_t> was = std::exchange(index_, {});
    const auto goes = [&](Id id) {
        const auto at = was.find(id.v);
        return at != was.end() && on_its_way(old[at->second]);
    };
    for (const Moving& m : old) {
        if (!on_its_way(m) || !w_.alive(m.id)) continue;
        Id above = w_.parent(m.id);
        while (above && !goes(above)) above = w_.parent(above);
        if (!above) list_under(m.id, old, was);
    }
}

void Smoothing::list_under(Id top, std::span<const Moving> old, const std::unordered_map<uint64_t, uint32_t>& was) {
    std::vector<std::pair<Id, uint32_t>> next{{top, kNone}};
    while (!next.empty()) {
        const auto [id, above] = next.back();
        next.pop_back();
        uint32_t here = kNone;
        if (w_.has<Placement>(id)) {
            here = uint32_t(moving_.size());
            index_.emplace(id.v, here);
            const auto at = was.find(id.v);
            Moving& m = moving_.emplace_back(at == was.end() ? Moving{id} : old[at->second]);
            m.above = above;
        }
        for (Handle kid : w_.kids(id)) next.push_back({kid.id, here});
    }
}

} // namespace dv::render
