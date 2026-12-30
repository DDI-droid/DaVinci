#include "davinci/lib/interact.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/trackpad.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <unordered_set>

#include "davinci/payloads.hpp"

namespace dv::input {

namespace {

// Below this a length or a ratio's denominator counts as zero.
constexpr double kTiny = 1e-9;
// Pointers a one-finger gesture and a two-finger gesture (pan with zoom, pinch, rotate) follow.
constexpr size_t kOneFinger = 1, kTwoFingers = 2;
constexpr uint8_t kManipulateSources = bit(Source::Finger);

float distance(Vec2 a, Vec2 b) { return std::hypot(a.x - b.x, a.y - b.y); }

// An angle difference brought into (-pi, pi].
float wrapped(float a) {
    constexpr float kTurn = float(2 * M_PI);
    a = std::fmod(a + float(M_PI), kTurn);
    if (a <= 0) a += kTurn;
    return a - float(M_PI);
}

double snap_to(double v, double step) { return step > 0 ? std::round(v / step) * step : v; }

Vec3 rotated(const Quat& q, Vec2 v) { return rotate(q, {v.x, v.y, 0}); }

WorldPlacement placement_of(World& w, Id id) {
    const WorldPlacement* wp = id ? w.get<WorldPlacement>(id) : nullptr;
    return wp ? *wp : WorldPlacement{};
}

bool is_pointer(const Input& in) { return in.kind == Kind::Pointer && !(in.flags & kPredicted); }

// A refusal is raised also on an entity this iPad may not change.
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

// Drag, resize and rotate: a one-pointer hold on the element, written through the hold port with the holder's constraints.
class Manipulate : public Recognizer {
public:
    Manipulate(GestureKind kind, Holds& holds) : kind_(kind), holds_(holds) {}
    GestureKind kind() const override { return kind_; }

    bool admit(const Input& down) override {
        World& w = router->world();
        std::optional<Source> category = source_category(w, down.source);
        if (tracking_ || !is_pointer(down) || !category || !(kManipulateSources & bit(*category))) return false;
        if (kind_ == GestureKind::Drag && moves_selection(*router, down)) return false;
        target_ = kind_ == GestureKind::Drag ? element.id : w.parent(element);
        const Placement* p = target_ ? w.get<Placement>(target_) : nullptr;
        if (!p || !read_affordance()) return false;
        tracking_ = true;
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
        if (in.phase == Phase::Move && !active_ && distance(in.screen, down_.screen) >= router->settings().slop) return begin(in);
        if (in.phase == Phase::Cancel && active_) return finish(Stage::Cancelled);
        if (active_ && (in.phase == Phase::Move || in.phase == Phase::Up)) apply(in);
        if (in.phase == Phase::Up && active_) finish(Stage::Ended);
        if (lifts(in)) lifted_ = true;
    }

    void won(PointerId) override {
        if (lifted_ || done_) return give_up();
        if (refused()) return stop(Stage::Refused);
        active_ = true;
        phase(Stage::Began);
    }

    void lost(PointerId) override {
        if (active_) return finish(Stage::Cancelled);
        give_up();
    }

    void tick(uint64_t) override {
        if (active_ && held_elsewhere()) return stop(Stage::Cancelled);
        if (!active_ || !hold_) return;
        HoldState s = holds_.state(hold_);
        if (s == HoldState::Refused) return stop(Stage::Refused);
        if (s == HoldState::Ended) return stop(Stage::Cancelled);
        // The main node took the mark off while this iPad was away, and a finger that rests raises nothing.
        World& w = router->world();
        if (w.alive(target_) && !w.has<Held>(target_)) w.set(target_, Held{router->viewer()});
    }

private:
    bool refused() { return refused_ || held_elsewhere() || (hold_ && holds_.state(hold_) == HoldState::Refused); }

    // Another iPad's finger has it.
    bool held_elsewhere() {
        const Held* held = router->world().get<Held>(target_);
        return held && held->viewer != router->viewer();
    }

    // Past the slop: a refused hold says so and steps out of the arena, so the touch goes on to what is underneath.
    void begin(const Input& in) {
        if (!refused()) {
            accept(in.pointer);
            if (active_) apply(in);
            return;
        }
        stop(Stage::Refused);
        reject(in.pointer);
    }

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

    Placement propose(const Input& in) {
        if (kind_ == GestureKind::Drag) return dragged(drag_, start_, frame_, down_.at, in.at);
        if (kind_ == GestureKind::Resize) return propose_resize(in);
        return propose_rotate(in);
    }

    // Scales about the anchor, in the target's own space at touch-down, and moves the target so the anchor stays put.
    Placement propose_resize(const Input& in) const {
        Placement p = start_;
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

    // Turns by the angle the finger swept about the pivot, summed move by move so crossing 180 degrees never jumps.
    Placement propose_rotate(const Input& in) {
        Placement p = start_;
        Vec2 pv = rotate_.pivot;
        Vec3 off = rotated(start_.rot, {start_.scale.x * pv.x, start_.scale.y * pv.y});
        Vec2d pivot{start_.pos.x + off.x, start_.pos.y + off.y};
        Vec2 to = to_local(frame_, in.at);
        float angle = float(std::atan2(to.y - pivot.y, to.x - pivot.x));
        if (!swept_) {
            Vec2 from = to_local(frame_, down_.at);
            last_angle_ = float(std::atan2(from.y - pivot.y, from.x - pivot.x));
            swept_ = true;
        }
        turned_ += wrapped(angle - last_angle_);
        last_angle_ = angle;
        p.rot = turn(constrain(rotate_, angle_of(start_.rot) + turned_));
        Vec3 now = rotated(p.rot, {start_.scale.x * pv.x, start_.scale.y * pv.y});
        p.pos.x = pivot.x - now.x;
        p.pos.y = pivot.y - now.y;
        return p;
    }

    void apply(const Input& in) {
        if (held_elsewhere()) return stop(Stage::Cancelled);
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
        if (hold_) holds_.cancel(hold_);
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
        raise_interaction(*router, target_, kind_, s, hold_, target_ == element.id ? Id{} : element.id);
    }

    // With RunsOn::Node only the gesture is raised, and code writes the result.
    void gesture(Stage s, const Input& in) {
        if (s == Stage::Changed && moved_ && in.at.x == last_.at.x && in.at.y == last_.at.y) return;
        const Id viewer = router->viewer();
        const Vec2d moved{in.at.x - down_.at.x, in.at.y - down_.at.y};
        if (kind_ == GestureKind::Drag) raise_phase(*router, element, Drag{s, {}, in.step, viewer, in.at, moved}, s);
        else if (kind_ == GestureKind::Resize) raise_phase(*router, element, Resize{s, {}, in.step, viewer, in.at, moved}, s);
        else raise_phase(*router, element, Rotate{s, {}, 0, in.step, viewer, in.at}, s);
        last_ = in;
        moved_ = true;
    }

    GestureKind kind_;
    Holds& holds_;
    PointerId pointer_ = 0;
    bool tracking_ = false;
    Input down_, last_;
    Id target_;
    Placement start_;
    float turned_ = 0, last_angle_ = 0;
    bool swept_ = false;
    WorldPlacement frame_, own_;
    Draggable drag_;
    Resizable resize_;
    Rotatable rotate_;
    RunsOn runs_ = RunsOn::Holder;
    Hash128 writes_;
    uint64_t hold_ = 0;
    bool active_ = false, refused_ = false, lifted_ = false, done_ = false, moved_ = false;
};

// The object eraser: each Erasable element it reaches is deleted whole, unless something below it may not be changed here.
class WholeEraser : public PathTool {
public:
    using PathTool::PathTool;

protected:
    float tool_radius() override {
        const ObjectEraser* o = active_tool<ObjectEraser>(router->world(), router->viewer());
        if (o) tool_ = *o;
        return o ? o->radius : -1;
    }

    void apply(Id e, const Erasable& er, const Input&, const Input&, double) override {
        if (!er.whole || erased_.count(e.v)) return;
        erased_.insert(e.v);
        if (!subtree_changeable(e)) return raise_interaction(*router, e, GestureKind::Erase, Stage::Refused, 0);
        uint64_t hold = one_touch(e, tool_.writes);
        if (!hold) return;
        raise_interaction(*router, e, GestureKind::Erase, Stage::Ended, hold);
        router->world().destroy(e);
        holds_.end(hold);
    }

private:
    bool subtree_changeable(Id e) {
        if (!router->may_change) return true;
        World& w = router->world();
        std::vector<Id> stack{e};
        while (!stack.empty()) {
            Id at = stack.back();
            stack.pop_back();
            if (!router->may_change(w, at)) return false;
            for (Id c : w.kids(at)) stack.push_back(c);
        }
        return true;
    }

    ObjectEraser tool_;
    std::unordered_set<uint64_t> erased_;
};

// Board navigation: one finger pans when fingers do not draw, two pan and zoom, keeping the board under the fingers.
class Navigate : public Recognizer {
public:
    GestureKind kind() const override { return GestureKind::Navigate; }
    // Ink keeps a finger it draws with unless a pan or zoom begins.
    uint32_t waits_for() const override { return engaged_ || active_ ? 0 : gesture_bit(GestureKind::Ink); }

    bool admit(const Input& down) override {
        std::optional<Source> category = source_category(router->world(), down.source);
        if (!is_pointer(down) || !category || *category != Source::Finger || points_.size() >= kTwoFingers) return false;
        points_[down.pointer] = down.screen;
        rebase();
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || !points_.count(in.pointer)) return;
        if (lifts(in)) {
            points_.erase(in.pointer);
            won_.erase(in.pointer);
            engaged_ = engaged_ && !points_.empty();
            rebase();
            return;
        }
        points_[in.pointer] = in.screen;
        bool pans = points_.size() == 1 && !draws_with(router->settings(), Source::Finger) && distance(in.screen, start_centre_) >= router->settings().slop;
        if (!engaged_ && (points_.size() == kTwoFingers || pans)) {
            engaged_ = true;
            accept_all();
        }
        if (active_ && engaged_) move();
    }

    void won(PointerId pointer) override {
        won_.insert(pointer);
        active_ = true;
    }
    void lost(PointerId pointer) override {
        points_.erase(pointer);
        won_.erase(pointer);
        active_ = !won_.empty();
        engaged_ = engaged_ && active_;
        rebase();
    }

private:
    void accept_all() {
        std::vector<PointerId> ids;
        for (auto& [id, p] : points_) ids.push_back(id);
        for (PointerId id : ids) accept(id);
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
        World& w = router->world();
        const ViewState* view = w.get<ViewState>(router->viewer());
        const Screen* screen = screen_for_view(w, router->viewer());
        if (view && screen) {
            start_view_ = *view;
            start_screen_ = *screen;
        }
        start_centre_ = centre();
        start_spread_ = spread();
    }

    void move() {
        World& w = router->world();
        const ViewState* current_view = w.get<ViewState>(router->viewer());
        const Screen* current_screen = screen_for_view(w, router->viewer());
        if (!current_view || !current_screen || points_.empty()) return;
        if (current_screen->size.x != start_screen_.size.x || current_screen->size.y != start_screen_.size.y ||
            current_screen->scale != start_screen_.scale) {
            rebase();
            return;
        }
        ViewState view = start_view_;
        if (points_.size() >= kTwoFingers && start_spread_ > kTiny) view.zoom = start_view_.zoom * spread() / start_spread_;
        Vec2d anchor = board_point(start_view_, start_screen_, start_centre_);
        Vec2 c = centre();
        view.camera.x = anchor.x - (c.x - start_screen_.size.x / 2) / view.zoom;
        view.camera.y = anchor.y - (c.y - start_screen_.size.y / 2) / view.zoom;
        w.set(router->viewer(), view);
    }

    std::map<PointerId, Vec2> points_;
    ViewState start_view_;
    Screen start_screen_;
    Vec2 start_centre_;
    float start_spread_ = 0;
    std::set<PointerId> won_;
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
        if (fired_ || !is_pointer(in) || (in.pointer != first_ && in.pointer != second_)) return;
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

    void won(PointerId) override {
        if (fired_) return;
        fired_ = true;
        if (kind_ == GestureKind::Tap) raise<Tap>();
        else if (kind_ == GestureKind::DoubleTap) raise<DoubleTap>();
        else raise<LongPress>();
    }

private:
    template <class E> void raise() { router->raise(element, E{down_.step, router->viewer(), down_.at}); }

    void fail() {
        if (first_) reject(*first_);
        if (second_) reject(*second_);
        if (held_) release(*first_);
        held_ = false;
    }

    GestureKind kind_;
    InteractSettings settings_;
    std::optional<PointerId> first_, second_;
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
    // Ink keeps the touch it draws with unless a pinch or rotation has both its pointers or has begun.
    uint32_t waits_for() const override {
        return kind_ == GestureKind::Drag || began_ || points_.size() == kTwoFingers ? 0 : gesture_bit(GestureKind::Ink);
    }

    bool admit(const Input& down) override {
        size_t need = kind_ == GestureKind::Drag ? kOneFinger : kTwoFingers;
        if (!is_pointer(down) || !wants(router->world(), element, kind_) || points_.size() >= need) return false;
        if (kind_ == GestureKind::Drag && moves_selection(*router, down)) return false;
        points_[down.pointer] = {down, down};
        return true;
    }

    void event(const Input& in) override {
        auto it = points_.find(in.pointer);
        if (!is_pointer(in) || it == points_.end()) return;
        it->second.second = in;
        size_t need = kind_ == GestureKind::Drag ? kOneFinger : kTwoFingers;
        if (!active_ && in.phase == Phase::Move && points_.size() == need && distance(in.screen, it->second.first.screen) >= router->settings().slop)
            for (auto& [id, p] : points_) accept(id);
        if (active_) raise(lifts(in) ? (in.phase == Phase::Up ? Stage::Ended : Stage::Cancelled) : Stage::Changed, in);
        if (lifts(in)) {
            active_ = false;
            points_.clear();
        }
    }

    void won(PointerId pointer) override {
        if (active_ || !points_.count(pointer)) return;
        active_ = began_ = true;
        raise(Stage::Began, points_[pointer].second);
    }

    void lost(PointerId) override {
        if (active_ && !points_.empty()) raise(Stage::Cancelled, points_.begin()->second.second);
        active_ = false;
        points_.clear();
    }

private:
    void raise(Stage s, const Input& in) {
        const Id viewer = router->viewer();
        auto [d0, d1] = points_.begin()->second;
        if (kind_ == GestureKind::Drag) return router->raise(element, Drag{s, {}, in.step, viewer, in.at, {d1.at.x - d0.at.x, d1.at.y - d0.at.y}});
        float scale = 1, rotation = 0;
        if (points_.size() == kTwoFingers) {
            auto [e0, e1] = std::next(points_.begin())->second;
            Vec2d a0{e0.at.x - d0.at.x, e0.at.y - d0.at.y}, a1{e1.at.x - d1.at.x, e1.at.y - d1.at.y};
            double l0 = std::hypot(a0.x, a0.y);
            scale = l0 > kTiny ? float(std::hypot(a1.x, a1.y) / l0) : 1.f;
            rotation = float(std::atan2(a1.y, a1.x) - std::atan2(a0.y, a0.x));
        }
        if (kind_ == GestureKind::Pinch) router->raise(element, Pinch{s, {}, scale, in.step, viewer, in.at});
        else router->raise(element, Rotate{s, {}, rotation, in.step, viewer, in.at});
    }

    GestureKind kind_;
    std::map<PointerId, std::pair<Input, Input>> points_;
    bool active_ = false, began_ = false;
};

// The library's escape: one finger swiped in from the left edge, which iPadOS leaves to apps (Moonlight, OpenParsec).
class EscapeSwipe : public Recognizer {
public:
    EscapeSwipe(float edge, float travel) : edge_(edge), travel_(travel) {}
    GestureKind kind() const override { return GestureKind::Escape; }
    bool admit(const Input& down) override {
        std::optional<Source> category = source_category(router->world(), down.source);
        if (!category || *category != Source::Finger || down.screen.x > edge_) return false;
        starts_[down.pointer] = down.screen;
        return true;
    }
    void event(const Input& in) override {
        auto it = starts_.find(in.pointer);
        if (it == starts_.end() || in.kind != Kind::Pointer) return;
        if (lifts(in)) {
            starts_.erase(it);
            return;
        }
        float across = in.screen.x - it->second.x, along = std::fabs(in.screen.y - it->second.y);
        if (across < travel_ || across <= along) return;
        starts_.clear();
        router->escape();
    }

private:
    float edge_, travel_;
    std::map<PointerId, Vec2> starts_;
};

template <class T> Router::TypeGetter type_getter() {
    return [](World& w) { return w.type<T>(); };
}

// A finger's next move marks the entity again if a second finger's refused gesture took the mark off.
void mark_held(World& w, Id entity, const Interaction& e) {
    const Held* held = w.get<Held>(entity);
    if (e.stage == Stage::Began || e.stage == Stage::Changed) {
        if (!held) w.set(entity, Held{e.viewer});
    } else if (held && held->viewer == e.viewer) {
        w.remove<Held>(entity);
    }
}

} // namespace

bool draws_with(const RouterSettings& s, Source source) {
    return source == Source::Pencil || (!s.pencil_only_draws && source == Source::Finger);
}

void raise_interaction(Router& r, Id element, GestureKind kind, Stage s, uint64_t hold, Id handle) {
    Interaction e;
    e.kind = kind;
    e.stage = s;
    e.step = r.screen_step();
    e.hold = hold;
    e.viewer = r.viewer();
    e.handle = handle;
    if (s == Stage::Refused) r.world().emit(element, e);
    else r.raise(element, e);
}

bool PathTool::admit(const Input& down) {
    std::optional<Source> category = source_category(router->world(), down.source);
    if (pointer_ || !is_pointer(down) || !category || !draws_with(router->settings(), *category) || tool_radius() < 0) return false;
    pointer_ = down.pointer;
    last_ = down;
    return true;
}

// One query along each segment of the path; the tool applies to each Erasable element it reaches.
void PathTool::event(const Input& in) {
    if (!is_pointer(in) || !pointer_ || in.pointer != *pointer_) return;
    if (in.phase == Phase::Down) accept(in.pointer);
    float points = in.phase == Phase::Cancel ? -1 : tool_radius();
    if (points < 0) return;
    World& w = router->world();
    double radius = points / (router->zoom() > 0 ? router->zoom() : 1);
    std::vector<Handle> reached = router->picking().touching(last_.at, in.at, in.step, radius);
    for (Handle h : reached)
        if (const Erasable* er = w.alive(h) ? w.get<Erasable>(h) : nullptr) apply(h.id, Erasable(*er), last_, in, radius);
    last_ = in;
}

uint64_t PathTool::one_touch(Id e, Hash128 writes) {
    World& w = router->world();
    uint64_t hold = 0;
    if (!router->may_change || router->may_change(w, e)) hold = holds_.claim(e, e, held_components(w, writes, kNoType));
    if (hold && holds_.state(hold) != HoldState::Refused) return hold;
    if (hold) holds_.cancel(hold);
    raise_interaction(*router, e, GestureKind::Erase, Stage::Refused, 0);
    return 0;
}

void register_types(World& w) {
    w.component<Input>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Tap>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<DoubleTap>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<LongPress>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Drag>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Resize>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Pinch>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Rotate>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Escape>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Action>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Interaction>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<Held>(Storage::Sparse, kTypeNoSave | kTypeNoCopy);
    w.component<HitShape>(Storage::Sparse);
    w.component<HandlesGestures>(Storage::Sparse);
    w.component<HitHistory>(Storage::Sparse);
    w.component<Gestures>(Storage::Sparse);
    w.component<Focus>(Storage::Sparse);
    w.component<ActionContext>(Storage::Sparse);
    w.component<Draggable>(Storage::Sparse);
    w.component<Resizable>(Storage::Sparse);
    w.component<Rotatable>(Storage::Sparse);
    w.component<Inkable>(Storage::Sparse);
    w.component<Erasable>(Storage::Table);
    w.component<ObjectEraser>(Storage::Sparse);
    w.component<ActiveTool>(Storage::Sparse);
    register_lasso(w);
    register_trackpad(w);
}

std::vector<TypeId> held_components(World& w, Hash128 list, TypeId fallback) {
    std::vector<TypeId> out;
    const PayloadBytes* bytes = list ? w.payloads().held(list, w.step_number()) : nullptr;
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

Placement dragged(const Draggable& d, const Placement& start, const WorldPlacement& parent, Vec2d from, Vec2d to) {
    const Vec2 a = to_local(parent, from), b = to_local(parent, to);
    const Vec2d moved{start.pos.x + (d.axes & kAxisX ? b.x - a.x : 0), start.pos.y + (d.axes & kAxisY ? b.y - a.y : 0)};
    const Vec2d at = constrain(d, {start.pos.x, start.pos.y}, moved);
    Placement p = start;
    p.pos.x = at.x;
    p.pos.y = at.y;
    return p;
}

float angle_of(const Quat& q) { return wrapped(2 * std::atan2(q.z, q.w)); }

Quat turn(float angle) { return {0, 0, std::sin(angle / 2), std::cos(angle / 2)}; }

// One writer per component: a component of the target another hold here still writes refuses the claim.
uint64_t LocalHolds::claim(Id, Id target, std::span<const TypeId> writes) {
    Held h;
    h.target = target;
    h.writes.assign(writes.begin(), writes.end());
    bool may = !may_change_ || may_change_(w_, target);
    bool taken = std::any_of(holds_.begin(), holds_.end(), [&](const auto& other) {
        const Held& o = other.second;
        if (o.target != target || o.state == HoldState::Refused || o.state == HoldState::Ended) return false;
        return std::any_of(writes.begin(), writes.end(), [&](TypeId t) { return std::find(o.writes.begin(), o.writes.end(), t) != o.writes.end(); });
    });
    h.state = may && !taken && w_.alive(target) ? HoldState::Granted : HoldState::Refused;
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
    router.recognize("dv.erase", machines::own_board_type, [&holds](Router&, Handle) { return std::make_unique<WholeEraser>(holds); });
    install_lasso(router);
    install_trackpad(router);
    router.recognize("dv.navigate", machines::own_board_type, [](Router&, Handle) { return std::make_unique<Navigate>(); });
    router.reserve_escape([edge = settings.escape_edge, travel = settings.escape_travel](Router&, Handle) {
        return std::make_unique<EscapeSwipe>(edge, travel);
    });
    World& w = router.world();
    if (!w.has_observer("dv.held")) w.on<Interaction>("dv.held", mark_held);
}

} // namespace dv::input
