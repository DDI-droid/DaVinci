#include "davinci/lib/interact.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <unordered_set>

#include "davinci/payloads.hpp"

namespace dv::input {

namespace {

// Below this a length or a ratio's denominator counts as zero.
constexpr double kTiny = 1e-9;
// The library's escape gesture: this many fingers drawn together to this share of their spread.
constexpr size_t kEscapeFingers = 4;
constexpr float kEscapeSqueeze = 0.6f;

constexpr uint8_t kManipulateSources = bit(Source::Finger) | bit(Source::Mouse) | bit(Source::Trackpad);

float distance(Vec2 a, Vec2 b) { return std::hypot(a.x - b.x, a.y - b.y); }

double snap_to(double v, double step) { return step > 0 ? std::round(v / step) * step : v; }

Vec3 rotated(const Quat& q, Vec2 v) { return rotate(q, {v.x, v.y, 0}); }

WorldPlacement placement_of(World& w, Id id) {
    const WorldPlacement* wp = id ? w.get<WorldPlacement>(id) : nullptr;
    return wp ? *wp : WorldPlacement{};
}

bool is_pointer(const Input& in) { return in.kind == Kind::Pointer && !(in.flags & kPredicted); }

// A refusal is told only on this iPad, so it reaches elements this iPad may not change.
template <class E> void raise_phase(Router& r, Id element, const E& e, Stage s) {
    if (s == Stage::Refused) r.world().emit(element, e);
    else r.raise(element, e);
}

bool lifts(const Input& in) { return in.phase == Phase::Up || in.phase == Phase::Cancel; }

const Gestures* wanted(World& w, Handle h) { return w.get<Gestures>(h); }

bool wants(World& w, Handle h, GestureKind k) {
    const Gestures* g = wanted(w, h);
    return g && (g->kinds & gesture_bit(k));
}

// The tool element the viewer's Pencil uses, if it carries component T.
template <class T> const T* active_tool(World& w, Id viewer) {
    const ActiveTool* t = w.get<ActiveTool>(viewer);
    return t && w.alive(t->tool) ? w.get<T>(t->tool) : nullptr;
}

bool draws_with(const Router& r, Source s) {
    return s == Source::Pencil || (!r.settings().pencil_only_draws && (s == Source::Finger || s == Source::Mouse));
}

// Drag, resize and rotate: a one-pointer hold on the element, written through the hold port with the holder's constraints.
class Manipulate : public Recognizer {
public:
    Manipulate(GestureKind kind, Holds& holds) : kind_(kind), holds_(holds) {}
    GestureKind kind() const override { return kind_; }

    bool admit(const Input& down) override {
        if (pointer_ || !is_pointer(down) || !(kManipulateSources & bit(down.source))) return false;
        World& w = router->world();
        target_ = kind_ == GestureKind::Drag ? element.id : w.parent(element);
        const Placement* p = target_ ? w.get<Placement>(target_) : nullptr;
        if (!p || !read_affordance()) return false;
        pointer_ = down.pointer;
        down_ = down;
        start_ = *p;
        frame_ = placement_of(w, w.parent(target_));
        own_ = placement_of(w, target_);
        if (runs_ == RunsOn::Node) return true;
        if (router->may_change && !router->may_change(w, target_)) {
            refused_ = true;
            return true;
        }
        hold_ = holds_.claim(element.id, target_, held_components(w, writes_, w.type<Placement>()));
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || in.pointer != pointer_ || done_) return;
        if (in.phase == Phase::Move && !active_ && distance(in.screen, down_.screen) >= router->settings().slop) accept(in.pointer);
        if (in.phase == Phase::Cancel && active_) return finish(Stage::Cancelled);
        if (active_ && (in.phase == Phase::Move || in.phase == Phase::Up)) apply(in);
        if (in.phase == Phase::Up && active_) finish(Stage::Ended);
        if (lifts(in)) lifted_ = true;
    }

    void won(uint32_t) override {
        if (lifted_ || done_) return give_up();
        if (refused_ || (hold_ && holds_.state(hold_) == HoldState::Refused)) {
            phase(Stage::Refused);
            done_ = true;
            return;
        }
        active_ = true;
        phase(Stage::Began);
    }

    void lost(uint32_t) override {
        if (active_) return finish(Stage::Cancelled);
        give_up();
    }

    void tick(uint64_t) override {
        if (!active_ || !hold_) return;
        HoldState s = holds_.state(hold_);
        if (s == HoldState::Refused) stop(Stage::Refused);
        else if (s == HoldState::Ended) stop(Stage::Cancelled);
    }

private:
    bool read_affordance() {
        World& w = router->world();
        if (kind_ == GestureKind::Drag) {
            const Draggable* d = w.get<Draggable>(element);
            if (d) drag_ = *d, runs_ = d->runs, writes_ = d->writes;
            return d != nullptr;
        }
        if (kind_ == GestureKind::Resize) {
            const Resizable* r = w.get<Resizable>(element);
            if (r) resize_ = *r, runs_ = r->runs, writes_ = r->writes;
            return r != nullptr;
        }
        const Rotatable* r = w.get<Rotatable>(element);
        if (r) rotate_ = *r, runs_ = r->runs, writes_ = r->writes;
        return r != nullptr;
    }

    Placement propose(const Input& in) const {
        Placement p = start_;
        Vec2 from = to_local(frame_, down_.at), to = to_local(frame_, in.at);
        if (kind_ == GestureKind::Drag) {
            Vec2d moved{start_.pos.x + (drag_.axes & kAxisX ? to.x - from.x : 0), start_.pos.y + (drag_.axes & kAxisY ? to.y - from.y : 0)};
            Vec2d at = constrain(drag_, {start_.pos.x, start_.pos.y}, moved);
            p.pos.x = at.x;
            p.pos.y = at.y;
            return p;
        }
        if (kind_ == GestureKind::Resize) {
            Vec2 a = resize_.anchor, p0 = to_local(own_, down_.at), p1 = to_local(own_, in.at);
            auto ratio = [&](float d1, float d0) { return std::fabs(d0) > kTiny ? d1 / d0 : 1.f; };
            Vec2 r{ratio(p1.x - a.x, p0.x - a.x), ratio(p1.y - a.y, p0.y - a.y)};
            if (resize_.keep_aspect) {
                float d0 = distance(p0, a);
                r.x = r.y = d0 > kTiny ? distance(p1, a) / d0 : 1.f;
            }
            Vec2 scale{resize_.axes & kAxisX ? start_.scale.x * r.x : start_.scale.x, resize_.axes & kAxisY ? start_.scale.y * r.y : start_.scale.y};
            scale = constrain(resize_, {start_.scale.x, start_.scale.y}, scale);
            p.scale.x = scale.x;
            p.scale.y = scale.y;
            Vec3 shift = rotated(start_.rot, {(start_.scale.x - scale.x) * a.x, (start_.scale.y - scale.y) * a.y});
            p.pos.x += shift.x;
            p.pos.y += shift.y;
            return p;
        }
        Vec2 pv = rotate_.pivot;
        Vec3 off = rotated(start_.rot, {start_.scale.x * pv.x, start_.scale.y * pv.y});
        Vec2d pivot{start_.pos.x + off.x, start_.pos.y + off.y};
        float a0 = float(std::atan2(from.y - pivot.y, from.x - pivot.x)), a1 = float(std::atan2(to.y - pivot.y, to.x - pivot.x));
        float angle = constrain(rotate_, angle_of(start_.rot) + (a1 - a0));
        p.rot = turn(angle);
        Vec3 now = rotated(p.rot, {start_.scale.x * pv.x, start_.scale.y * pv.y});
        p.pos.x = pivot.x - now.x;
        p.pos.y = pivot.y - now.y;
        return p;
    }

    void apply(const Input& in) {
        if (runs_ == RunsOn::Node) return gesture(Stage::Changed, in);
        HoldState s = holds_.state(hold_);
        if (s == HoldState::Refused) return stop(Stage::Refused);
        if (s == HoldState::Ended) return stop(Stage::Cancelled);
        Placement p = propose(in);
        World& w = router->world();
        const Placement* now = w.get<Placement>(target_);
        if (!now || std::memcmp(&p, now, sizeof(p)) == 0) return;
        holds_.write(hold_, w.type<Placement>(), &p);
        phase(Stage::Changed);
    }

    void finish(Stage s) {
        if (runs_ == RunsOn::Node) gesture(s, moved_ ? last_ : down_);
        else phase(s);
        if (hold_) s == Stage::Ended ? holds_.end(hold_) : holds_.cancel(hold_);
        hold_ = 0;
        active_ = false;
        done_ = true;
    }

    void stop(Stage s) {
        phase(s);
        hold_ = 0;
        active_ = false;
        done_ = true;
    }

    void give_up() {
        if (hold_) holds_.cancel(hold_);
        hold_ = 0;
        done_ = true;
    }

    void phase(Stage s) {
        if (runs_ == RunsOn::Node) return gesture(s, down_);
        Interaction e;
        e.kind = kind_;
        e.stage = s;
        e.step = router->screen_step();
        e.hold = hold_;
        e.viewer = router->viewer();
        e.handle = target_ == element.id ? Id{} : element.id;
        raise_phase(*router, target_, e, s);
    }

    // On the node, the element's owner gets the gesture and writes the result itself.
    void gesture(Stage s, const Input& in) {
        if (s == Stage::Changed && moved_ && in.at.x == last_.at.x && in.at.y == last_.at.y) return;
        Gesture g;
        g.kind = kind_;
        g.stage = s;
        g.pointers = 1;
        g.step = in.step;
        g.viewer = router->viewer();
        g.at = in.at;
        g.translation = {in.at.x - down_.at.x, in.at.y - down_.at.y};
        raise_phase(*router, element, g, s);
        last_ = in;
        moved_ = true;
    }

    GestureKind kind_;
    Holds& holds_;
    uint32_t pointer_ = 0;
    Input down_, last_;
    Id target_;
    Placement start_;
    WorldPlacement frame_, own_;
    Draggable drag_;
    Resizable resize_;
    Rotatable rotate_;
    RunsOn runs_ = RunsOn::Holder;
    Hash128 writes_;
    uint64_t hold_ = 0;
    bool active_ = false, refused_ = false, lifted_ = false, done_ = false, moved_ = false;
};

// Ink starts at touch-down and is deleted if another gesture wins the pointer.
class InkStroke : public Recognizer {
public:
    explicit InkStroke(const ink::Brush& brush) : brush_(brush) {}
    GestureKind kind() const override { return GestureKind::Ink; }

    bool admit(const Input& down) override {
        World& w = router->world();
        if (stroke_ || !is_pointer(down) || !draws_with(*router, down.source)) return false;
        if (active_tool<ObjectEraser>(w, router->viewer()) || active_tool<PartialEraser>(w, router->viewer())) return false;
        pointer_ = down.pointer;
        down_ = down;
        Placement at;
        at.pos = {down.at.x, down.at.y, 0};
        ink::Pen pen{float(router->zoom()), down.altitude != 0, down.roll != 0};
        stroke_ = ink::begin(w, brush_, pen, at, root(w));
        add(down);
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || in.pointer != pointer_ || !stroke_) return;
        if (in.phase == Phase::Cancel) return erase();
        if (in.phase != Phase::Down) add(in);
        if (in.phase == Phase::Up) ink::end(router->world(), stroke_);
    }

    void lost(uint32_t) override { erase(); }

private:
    void add(const Input& in) {
        ink::Sample s{float(in.at.x - down_.at.x), float(in.at.y - down_.at.y), in.pressure, float(double(in.time_ns - down_.time_ns) / 1e6),
                      in.altitude, in.azimuth, in.roll};
        ink::add(router->world(), stroke_, std::span<const ink::Sample>(&s, 1));
    }

    void erase() {
        if (stroke_ && router->world().alive(stroke_)) router->world().destroy(stroke_);
        stroke_ = {};
    }

    ink::Brush brush_;
    uint32_t pointer_ = 0;
    Input down_;
    Id stroke_;
};

// Erasers: along the Pencil's path, an object eraser deletes each Erasable element whole, a partial one cuts it.
class Eraser : public Recognizer {
public:
    explicit Eraser(Holds& holds) : holds_(holds) {}
    GestureKind kind() const override { return GestureKind::Erase; }

    bool admit(const Input& down) override {
        World& w = router->world();
        if (pointer_ || !is_pointer(down) || !draws_with(*router, down.source)) return false;
        if (const ObjectEraser* o = active_tool<ObjectEraser>(w, router->viewer())) whole_ = *o;
        if (const PartialEraser* c = active_tool<PartialEraser>(w, router->viewer())) cut_ = *c;
        if (!whole_ && !cut_) return false;
        pointer_ = down.pointer;
        last_ = down;
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || in.pointer != pointer_) return;
        if (in.phase == Phase::Down) accept(in.pointer);
        if (in.phase == Phase::Cancel) return;
        erase_along(last_, in);
        last_ = in;
    }

private:
    void erase_along(const Input& from, const Input& to) {
        World& w = router->world();
        float radius_points = whole_ ? whole_->radius : cut_->radius;
        double radius = radius_points / (router->zoom() > 0 ? router->zoom() : 1);
        double length = std::hypot(to.at.x - from.at.x, to.at.y - from.at.y);
        int samples = 1 + int(length / std::max(radius, kTiny));
        std::vector<Id> touched;
        for (int i = 0; i <= samples; ++i) {
            double t = double(i) / samples;
            Vec2d p{from.at.x + (to.at.x - from.at.x) * t, from.at.y + (to.at.y - from.at.y) * t};
            for (Handle h : router->picking().touching(p, to.step, radius))
                if (std::find(touched.begin(), touched.end(), h.id) == touched.end()) touched.push_back(h.id);
        }
        for (Id e : touched) {
            const Erasable* er = w.get<Erasable>(e);
            if (!er) continue;
            if (whole_ && er->whole && !erased_.count(e.v)) erase_whole(e);
            else if (cut_ && er->cut) cut(e, from, to, radius);
        }
    }

    // A one-touch hold per element hit; refused elements stay, with a Refused event for feedback.
    uint64_t one_touch(Id e, Hash128 writes) {
        World& w = router->world();
        if (router->may_change && !router->may_change(w, e)) return 0;
        uint64_t hold = holds_.claim(e, e, held_components(w, writes, kNoType));
        if (holds_.state(hold) != HoldState::Refused) return hold;
        holds_.cancel(hold);
        return 0;
    }

    void erase_whole(Id e) {
        erased_.insert(e.v);
        uint64_t hold = one_touch(e, whole_->writes);
        notify(e, hold ? Stage::Ended : Stage::Refused, hold);
        if (!hold) return;
        router->world().destroy(e);
        holds_.end(hold);
    }

    void cut(Id e, const Input& from, const Input& to, double radius) {
        uint64_t hold = one_touch(e, cut_->writes);
        if (!hold) return notify(e, Stage::Refused, 0);
        Cut c;
        c.step = to.step;
        c.viewer = router->viewer();
        c.from = from.at;
        c.to = to.at;
        c.radius = radius;
        router->raise(e, c);
        holds_.end(hold);
    }

    void notify(Id e, Stage s, uint64_t hold) {
        Interaction i;
        i.kind = GestureKind::Erase;
        i.stage = s;
        i.step = router->screen_step();
        i.hold = hold;
        i.viewer = router->viewer();
        raise_phase(*router, e, i, s);
    }

    Holds& holds_;
    uint32_t pointer_ = 0;
    Input last_;
    std::optional<ObjectEraser> whole_;
    std::optional<PartialEraser> cut_;
    std::unordered_set<uint64_t> erased_;
};

// Board navigation: one finger pans when fingers do not draw, two pan and zoom, keeping the board under the fingers.
class Navigate : public Recognizer {
public:
    GestureKind kind() const override { return GestureKind::Navigate; }

    bool admit(const Input& down) override {
        if (!is_pointer(down) || down.source != Source::Finger || points_.size() >= 2) return false;
        points_[down.pointer] = down.screen;
        rebase();
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || !points_.count(in.pointer)) return;
        if (lifts(in)) {
            points_.erase(in.pointer);
            engaged_ = engaged_ && !points_.empty();
            rebase();
            return;
        }
        points_[in.pointer] = in.screen;
        bool pans = points_.size() == 1 && !draws_with(*router, Source::Finger) && distance(in.screen, start_centre_) >= router->settings().slop;
        if (!engaged_ && (points_.size() == 2 || pans)) {
            engaged_ = true;
            accept_all();
        }
        if (active_ && engaged_) move();
    }

    void won(uint32_t) override { active_ = true; }
    void lost(uint32_t pointer) override {
        points_.erase(pointer);
        active_ = engaged_ = false;
        rebase();
    }

private:
    void accept_all() {
        std::vector<uint32_t> ids;
        for (auto& [id, p] : points_) ids.push_back(id);
        for (uint32_t id : ids) accept(id);
    }

    Vec2 centre() const {
        Vec2 c{};
        for (auto& [id, p] : points_) c = {c.x + p.x / float(points_.size()), c.y + p.y / float(points_.size())};
        return c;
    }

    float spread() const {
        Vec2 c = centre();
        float s = 0;
        for (auto& [id, p] : points_) s += distance(p, c) / float(points_.size());
        return s;
    }

    void rebase() {
        const Viewer* v = router->world().get<Viewer>(router->viewer());
        if (v) start_view_ = *v;
        start_centre_ = centre();
        start_spread_ = spread();
    }

    void move() {
        World& w = router->world();
        if (!w.get<Viewer>(router->viewer()) || points_.empty()) return;
        Viewer v = start_view_;
        if (points_.size() >= 2 && start_spread_ > kTiny) v.zoom = start_view_.zoom * spread() / start_spread_;
        Vec2d anchor = board_point(start_view_, start_centre_);
        Vec2 c = centre();
        v.camera.x = anchor.x - (c.x - v.screen.x / 2) / v.zoom;
        v.camera.y = anchor.y - (c.y - v.screen.y / 2) / v.zoom;
        w.set(router->viewer(), v);
    }

    std::map<uint32_t, Vec2> points_;
    Viewer start_view_;
    Vec2 start_centre_;
    float start_spread_ = 0;
    bool active_ = false, engaged_ = false;
};

// Taps, double taps and long presses, for elements whose Gestures ask for them.
class Press : public Recognizer {
public:
    Press(GestureKind kind, InteractSettings s) : kind_(kind), settings_(std::move(s)) {}
    GestureKind kind() const override { return kind_; }
    uint32_t waits_for() const override {
        bool doubles = kind_ == GestureKind::Tap && wants(router->world(), element, GestureKind::DoubleTap);
        return doubles ? gesture_bit(GestureKind::DoubleTap) : 0;
    }

    bool admit(const Input& down) override {
        if (!is_pointer(down) || !wants(router->world(), element, kind_)) return false;
        if (kind_ == GestureKind::DoubleTap && first_lifted_ && !second_ && down.time_ns <= first_down_ + settings_.double_tap_ns) {
            second_ = down.pointer;
            down_ = down;
            return true;
        }
        if (first_) return false;
        first_ = down.pointer;
        first_down_ = down.time_ns;
        down_ = down;
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || (in.pointer != first_ && in.pointer != second_)) return;
        if (in.phase == Phase::Cancel || (in.phase == Phase::Move && distance(in.screen, down_.screen) >= router->settings().slop))
            return fail();
        if (in.phase != Phase::Up) return;
        if (kind_ == GestureKind::Tap) return accept(in.pointer);
        if (kind_ == GestureKind::LongPress) return fail();
        if (in.pointer != second_) {
            first_lifted_ = true;
            hold(*first_);
            held_ = true;
            return;
        }
        accept(*second_);
        accept(*first_);
        if (held_) release(*first_);
        held_ = false;
    }

    void tick(uint64_t now) override {
        if (kind_ == GestureKind::LongPress && first_ && !fired_ && now >= down_.time_ns + settings_.long_press_ns) accept(*first_);
        if (kind_ == GestureKind::DoubleTap && first_lifted_ && !second_ && now > first_down_ + settings_.double_tap_ns) fail();
    }

    void won(uint32_t) override {
        if (fired_) return;
        fired_ = true;
        Gesture g;
        g.kind = kind_;
        g.stage = Stage::Ended;
        g.pointers = 1;
        g.step = down_.step;
        g.viewer = router->viewer();
        g.at = down_.at;
        router->raise(element, g);
    }

private:
    void fail() {
        if (first_) reject(*first_);
        if (second_) reject(*second_);
        if (held_) release(*first_);
        held_ = false;
    }

    GestureKind kind_;
    InteractSettings settings_;
    std::optional<uint32_t> first_, second_;
    bool first_lifted_ = false;
    uint64_t first_down_ = 0;
    Input down_;
    bool fired_ = false, held_ = false;
};

// Drag, pinch and rotate gestures raised on elements that ask for them; their code decides what they mean.
class Continuous : public Recognizer {
public:
    explicit Continuous(GestureKind kind) : kind_(kind) {}
    GestureKind kind() const override { return kind_; }

    bool admit(const Input& down) override {
        size_t need = kind_ == GestureKind::Drag ? 1 : 2;
        if (!is_pointer(down) || !wants(router->world(), element, kind_) || points_.size() >= need) return false;
        points_[down.pointer] = {down, down};
        return true;
    }

    void event(const Input& in) override {
        auto it = points_.find(in.pointer);
        if (!is_pointer(in) || it == points_.end()) return;
        it->second.second = in;
        size_t need = kind_ == GestureKind::Drag ? 1 : 2;
        if (!active_ && in.phase == Phase::Move && points_.size() == need && distance(in.screen, it->second.first.screen) >= router->settings().slop)
            for (auto& [id, p] : points_) accept(id);
        if (active_) raise(lifts(in) ? (in.phase == Phase::Up ? Stage::Ended : Stage::Cancelled) : Stage::Changed, in);
        if (lifts(in)) {
            active_ = false;
            points_.clear();
        }
    }

    void won(uint32_t pointer) override {
        if (active_ || !points_.count(pointer)) return;
        active_ = true;
        raise(Stage::Began, points_[pointer].second);
    }

    void lost(uint32_t) override {
        if (active_ && !points_.empty()) raise(Stage::Cancelled, points_.begin()->second.second);
        active_ = false;
        points_.clear();
    }

private:
    void raise(Stage s, const Input& in) {
        Gesture g;
        g.kind = kind_;
        g.stage = s;
        g.pointers = uint8_t(points_.size());
        g.step = in.step;
        g.viewer = router->viewer();
        g.at = in.at;
        auto [d0, d1] = points_.begin()->second;
        g.translation = {d1.at.x - d0.at.x, d1.at.y - d0.at.y};
        if (points_.size() == 2) {
            auto [e0, e1] = std::next(points_.begin())->second;
            Vec2d a0{e0.at.x - d0.at.x, e0.at.y - d0.at.y}, a1{e1.at.x - d1.at.x, e1.at.y - d1.at.y};
            double l0 = std::hypot(a0.x, a0.y);
            g.scale = l0 > kTiny ? float(std::hypot(a1.x, a1.y) / l0) : 1.f;
            g.rotation = float(std::atan2(a1.y, a1.x) - std::atan2(a0.y, a0.x));
        }
        router->raise(element, g);
    }

    GestureKind kind_;
    std::map<uint32_t, std::pair<Input, Input>> points_;
    bool active_ = false;
};

// The library's escape gesture: four fingers drawn together.
class Escape : public Recognizer {
public:
    GestureKind kind() const override { return GestureKind::Escape; }
    bool admit(const Input& down) override {
        if (down.source != Source::Finger) return false;
        points_[down.pointer] = {down.screen, down.screen};
        return true;
    }
    void event(const Input& in) override {
        auto it = points_.find(in.pointer);
        if (it == points_.end() || in.kind != Kind::Pointer) return;
        if (lifts(in)) {
            points_.erase(it);
            return;
        }
        it->second.second = in.screen;
        if (points_.size() == kEscapeFingers && spread(true) < kEscapeSqueeze * spread(false)) {
            points_.clear();
            router->escape();
        }
    }

private:
    float spread(bool now) const {
        Vec2 c{};
        for (auto& [id, p] : points_) {
            Vec2 v = now ? p.second : p.first;
            c = {c.x + v.x / float(points_.size()), c.y + v.y / float(points_.size())};
        }
        float s = 0;
        for (auto& [id, p] : points_) s += distance(now ? p.second : p.first, c);
        return s;
    }
    std::map<uint32_t, std::pair<Vec2, Vec2>> points_;
};

template <class T> Router::TypeGetter type_getter() {
    return [](World& w) { return w.type<T>(); };
}

} // namespace

void register_types(World& w) {
    w.component<Input>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Gesture>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Action>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Interaction>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Cut>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<InputRules>(Storage::Sparse);
    w.component<HitHistory>(Storage::Sparse);
    w.component<Gestures>(Storage::Sparse);
    w.component<Focus>(Storage::Sparse);
    w.component<ActionContext>(Storage::Sparse);
    w.component<Draggable>(Storage::Sparse);
    w.component<Resizable>(Storage::Sparse);
    w.component<Rotatable>(Storage::Sparse);
    w.component<Erasable>(Storage::Sparse);
    w.component<ObjectEraser>(Storage::Sparse);
    w.component<PartialEraser>(Storage::Sparse);
    w.component<ActiveTool>(Storage::Sparse);
}

std::vector<TypeId> held_components(World& w, Hash128 list, TypeId fallback) {
    std::vector<TypeId> out;
    const std::vector<std::byte>* bytes = list ? w.payloads().held(list, w.step_number()) : nullptr;
    if (bytes)
        for (size_t i = 0; i + sizeof(uint64_t) <= bytes->size(); i += sizeof(uint64_t)) {
            uint64_t t;
            std::memcpy(&t, bytes->data() + i, sizeof(t));
            out.push_back(TypeId(t));
        }
    if (out.empty() && fallback != kNoType) out.push_back(fallback);
    return out;
}

Vec2d constrain(const Draggable& d, Vec2d start, Vec2d proposed) {
    Vec2d p{d.axes & kAxisX ? snap_to(proposed.x, d.snap.x) : start.x, d.axes & kAxisY ? snap_to(proposed.y, d.snap.y) : start.y};
    return {std::clamp(p.x, d.min.x, d.max.x), std::clamp(p.y, d.min.y, d.max.y)};
}

Vec2 constrain(const Resizable& r, Vec2 start, Vec2 proposed) {
    Vec2 p{r.axes & kAxisX ? float(snap_to(proposed.x, r.snap)) : start.x, r.axes & kAxisY ? float(snap_to(proposed.y, r.snap)) : start.y};
    return {std::clamp(p.x, r.min_scale.x, r.max_scale.x), std::clamp(p.y, r.min_scale.y, r.max_scale.y)};
}

float constrain(const Rotatable& r, float proposed) { return std::clamp(float(snap_to(proposed, r.snap)), r.min_angle, r.max_angle); }

float angle_of(const Quat& q) { return 2 * std::atan2(q.z, q.w); }

Quat turn(float angle) { return {0, 0, std::sin(angle / 2), std::cos(angle / 2)}; }

uint64_t LocalHolds::claim(Id, Id target, std::span<const TypeId> writes) {
    Held h;
    h.target = target;
    h.writes.assign(writes.begin(), writes.end());
    bool may = !may_change_ || may_change_(w_, target);
    h.state = may && w_.alive(target) && w_.owns(target) ? HoldState::Granted : HoldState::Refused;
    holds_[next_] = h;
    return next_++;
}

HoldState LocalHolds::state(uint64_t hold) {
    auto it = holds_.find(hold);
    return it == holds_.end() ? HoldState::Ended : it->second.state;
}

bool LocalHolds::write(uint64_t hold, TypeId type, const void* value) {
    auto it = holds_.find(hold);
    if (it == holds_.end() || it->second.state == HoldState::Refused || it->second.state == HoldState::Ended) return false;
    const auto& writes = it->second.writes;
    if (std::find(writes.begin(), writes.end(), type) == writes.end() || !w_.alive(it->second.target)) return false;
    w_.set_raw(it->second.target, type, value);
    return true;
}

void LocalHolds::end(uint64_t hold) { holds_.erase(hold); }
void LocalHolds::cancel(uint64_t hold) { holds_.erase(hold); }

void install(Router& router, Holds& holds, InteractSettings settings) {
    for (GestureKind k : {GestureKind::Tap, GestureKind::DoubleTap, GestureKind::LongPress})
        router.recognize("dv.press." + std::to_string(int(k)), type_getter<Gestures>(),
                         [k, settings](Router&, Handle) { return std::make_unique<Press>(k, settings); });
    for (GestureKind k : {GestureKind::Drag, GestureKind::Pinch, GestureKind::Rotate})
        router.recognize("dv.gesture." + std::to_string(int(k)), type_getter<Gestures>(),
                         [k](Router&, Handle) { return std::make_unique<Continuous>(k); });
    router.recognize("dv.drag", type_getter<Draggable>(), [&holds](Router&, Handle) { return std::make_unique<Manipulate>(GestureKind::Drag, holds); });
    router.recognize("dv.resize", type_getter<Resizable>(), [&holds](Router&, Handle) { return std::make_unique<Manipulate>(GestureKind::Resize, holds); });
    router.recognize("dv.rotate", type_getter<Rotatable>(), [&holds](Router&, Handle) { return std::make_unique<Manipulate>(GestureKind::Rotate, holds); });
    router.recognize("dv.ink", type_getter<Root>(), [brush = settings.brush](Router&, Handle) { return std::make_unique<InkStroke>(brush); });
    router.recognize("dv.erase", type_getter<Root>(), [&holds](Router&, Handle) { return std::make_unique<Eraser>(holds); });
    router.recognize("dv.navigate", type_getter<Root>(), [](Router&, Handle) { return std::make_unique<Navigate>(); });
    router.reserve_escape([](Router&, Handle) { return std::make_unique<Escape>(); });
}

} // namespace dv::input
