#include "davinci/lib/lasso.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"

namespace dv::input {

namespace {

// Screen points between two points of the loop.
constexpr double kPointSpacing = 3;
// Below this a height counts as none.
constexpr double kTiny = 1e-9;
// The systems without which the touches do nothing.
constexpr const char* kLasso = "dv.lasso";
constexpr const char* kSelection = "dv.selection";

bool is_pointer(const Input& in) { return in.kind == Kind::Pointer && !(in.flags & kPredicted); }

double distance(Vec2d a, Vec2d b) { return std::hypot(a.x - b.x, a.y - b.y); }

bool past_slop(const Router& r, const Input& down, const Input& in) {
    return std::hypot(in.screen.x - down.screen.x, in.screen.y - down.screen.y) >= r.settings().slop;
}

double board_units(double points, double zoom) { return points / (zoom > 0 ? zoom : 1); }

Box2 box_of(const WorldPlacement& at) { return {{at.bmin.x, at.bmin.y}, {at.bmax.x, at.bmax.y}}; }

void include(Box2& box, const Box2& other) {
    box.min = {std::min(box.min.x, other.min.x), std::min(box.min.y, other.min.y)};
    box.max = {std::max(box.max.x, other.max.x), std::max(box.max.y, other.max.y)};
}

Vec2d on_board(const WorldPlacement& at, Vec2 p) {
    const Vec3 r = rotate(at.rot, {p.x * at.scale.x, p.y * at.scale.y, 0});
    return {at.pos.x + r.x, at.pos.y + r.y};
}

// What a loop goes around. Its edges are kept in bands by height, so that each point is tested against few of them.
class Area {
public:
    explicit Area(const LassoLoop& loop) {
        for (uint32_t i = 0; i < loop.count; ++i) include(box_, {loop.points[i], loop.points[i]});
        band_height_ = std::max((box_.max.y - box_.min.y) / double(bands_.size()), kTiny);
        for (uint32_t i = 0; i < loop.count; ++i) add({loop.points[i], loop.points[(i + 1) % loop.count]});
    }

    // Also where the loop crosses itself: it goes around the point more often one way than the other.
    bool holds(Vec2d p) const {
        if (!box_.overlaps({p, p})) return false;
        int turns = 0;
        for (const Edge& e : bands_[band_of(p.y)]) {
            if ((e.from.y <= p.y) == (e.to.y <= p.y)) continue;
            const double x = e.from.x + (p.y - e.from.y) * (e.to.x - e.from.x) / (e.to.y - e.from.y);
            if (x > p.x) turns += e.to.y > e.from.y ? 1 : -1;
        }
        return turns != 0;
    }

    // Whether the line comes near enough to the box that parts of it may lie on either side.
    bool line_near(const Box2& box) const {
        if (!box_.overlaps(box)) return false;
        for (size_t band = band_of(box.min.y); band <= band_of(box.max.y); ++band)
            for (const Edge& e : bands_[band])
                if (e.box().overlaps(box)) return true;
        return false;
    }

private:
    struct Edge {
        Vec2d from, to;
        Box2 box() const { return {{std::min(from.x, to.x), std::min(from.y, to.y)}, {std::max(from.x, to.x), std::max(from.y, to.y)}}; }
    };

    size_t band_of(double y) const { return size_t(std::clamp((y - box_.min.y) / band_height_, 0.0, double(bands_.size() - 1))); }

    void add(const Edge& e) {
        const Box2 box = e.box();
        for (size_t band = band_of(box.min.y); band <= band_of(box.max.y); ++band) bands_[band].push_back(e);
    }

    Box2 box_;
    double band_height_ = 0;
    std::array<std::vector<Edge>, 256> bands_;
};

double part_of_line(World& w, const Area& area, Id stroke, const WorldPlacement& at) {
    const std::vector<Vec2> outline = ink::outline(w, stroke);
    double whole = 0, inside = 0;
    for (size_t i = 0; i < outline.size(); ++i) {
        const Vec2d a = on_board(at, outline[i]), b = on_board(at, outline[(i + 1) % outline.size()]);
        const double length = distance(a, b);
        whole += length;
        if (area.holds({(a.x + b.x) / 2, (a.y + b.y) / 2})) inside += length;
    }
    return whole > 0 ? inside / whole : 0;
}

double part_of_box(const Area& area, const Bounds& bounds, const WorldPlacement& at) {
    constexpr int kSide = 8;
    int inside = 0;
    for (int i = 0; i < kSide * kSide; ++i) {
        const float x = (float(i % kSide) + 0.5f) / kSide, y = (float(i / kSide) + 0.5f) / kSide;
        inside += area.holds(on_board(at, {bounds.min.x + x * (bounds.max.x - bounds.min.x), bounds.min.y + y * (bounds.max.y - bounds.min.y)}));
    }
    return double(inside) / (kSide * kSide);
}

double part_inside(World& w, const Area& area, Id id, const Bounds& bounds) {
    const WorldPlacement* at = w.get<WorldPlacement>(id);
    if (!at) return 0;
    if (!area.line_near(box_of(*at))) return area.holds({at->bmin.x, at->bmin.y}) ? 1 : 0;
    return w.has<ink::Stroke>(id) ? part_of_line(w, area, id, *at) : part_of_box(area, bounds, *at);
}

// f(entity, bounds) for the thing itself, or for what is in it when it is a group without a size.
template <class F> void each_sized(World& w, Id id, const F& f) {
    const Bounds* bounds = w.get<Bounds>(id);
    if (bounds && bounds->min.x <= bounds->max.x) return f(id, *bounds);
    for (Handle kid : w.kids(id)) each_sized(w, kid.id, f);
}

double share_inside(World& w, const Area& area, Id id) {
    double sum = 0;
    int parts = 0;
    each_sized(w, id, [&](Id part, const Bounds& bounds) {
        sum += part_inside(w, area, part, bounds);
        ++parts;
    });
    return parts ? sum / parts : 0;
}

// Without what stands on another of them, which takes it along.
std::vector<Id> outermost(World& w, std::vector<Id> ids) {
    std::unordered_set<uint64_t> bearing;
    for (Id id : ids)
        if (!w.kids(id).empty()) bearing.insert(id.v);
    const auto borne = [&](Id id) {
        for (Id up = w.parent(id); up; up = w.parent(up))
            if (bearing.count(up.v)) return true;
        return false;
    };
    if (!bearing.empty()) std::erase_if(ids, borne);
    return ids;
}

std::vector<Id> picked(World& w, const Area& area, float share) {
    std::vector<Id> out;
    const auto consider = [&](Id id) {
        if (share_inside(w, area, id) > share) out.push_back(id);
    };
    w.query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) { consider(id); });
    w.query<const Draggable>().without<ink::Stroke>().each([&](Id id, const Draggable&) { consider(id); });
    return outermost(w, std::move(out));
}

std::vector<Id> selected_in(World& w, Id view) {
    std::vector<Id> out;
    w.query<const Selected>().each([&](Id id, const Selected& s) {
        if (s.viewer == view) out.push_back(id);
    });
    return out;
}

void deselect(World& w, Id view) {
    for (Id id : selected_in(w, view)) w.remove<Selected>(id);
}

template <class T> std::vector<Id> all_with(World& w) {
    std::vector<Id> out;
    w.query<const T>().each([&](Id id, const T&) { out.push_back(id); });
    return out;
}

// "dv.lasso": a loop ends the selection before it as it begins, and picks the next one as it closes.
void follow_loops(World& w) {
    for (Id view : all_with<LassoLoop>(w)) {
        deselect(w, view);
        const LassoLoop& loop = *w.get<LassoLoop>(view);
        if (!loop.closed) continue;
        std::vector<Id> next;
        if (const Lasso* tool = active_tool<Lasso>(w, view)) next = picked(w, Area(loop), tool->inside);
        for (Id id : next) w.set(id, Selected{view});
        w.remove<LassoLoop>(view);
    }
}

// One selected thing under way: where it stood as the drag began, and its limits.
struct Carried {
    Id id;
    Placement start;
    WorldPlacement parent;
    Draggable limits;
};

bool held_elsewhere(World& w, Id id, Id view) {
    const Held* held = w.get<Held>(id);
    return held && held->viewer != view;
}

bool may_move(World& w, Id id) { return w.has<ink::Stroke>(id) || w.has<Draggable>(id); }

std::vector<Carried> taken_along(World& w, Id view) {
    std::vector<Id> movable = selected_in(w, view);
    std::erase_if(movable, [&](Id id) { return !may_move(w, id); });
    std::vector<Carried> out;
    for (Id id : outermost(w, std::move(movable))) {
        const Placement* start = w.get<Placement>(id);
        if (!start || held_elsewhere(w, id, view)) continue;
        const Id parent = w.parent(id);
        const WorldPlacement* on = parent ? w.get<WorldPlacement>(parent) : nullptr;
        const Draggable* limits = w.get<Draggable>(id);
        out.push_back({id, *start, on ? *on : WorldPlacement{}, limits ? *limits : Draggable{}});
    }
    return out;
}

// Raises what a drag of this thing alone would.
void tell(World& w, Id view, const SelectionDrag& drag, const Carried& thing, Stage stage) {
    if (thing.limits.runs == RunsOn::Node)
        return w.emit(thing.id, Drag{stage, {}, drag.step, view, drag.to, {drag.to.x - drag.from.x, drag.to.y - drag.from.y}});
    Interaction e;
    e.stage = stage;
    e.step = drag.step;
    e.viewer = view;
    w.emit(thing.id, e);
}

void carry(World& w, Id view, const SelectionDrag& drag, const Carried& thing) {
    if (thing.limits.runs == RunsOn::Holder) {
        const Placement next = dragged(thing.limits, thing.start, thing.parent, drag.from, drag.to);
        if (std::memcmp(&next, w.get<Placement>(thing.id), sizeof(next)) == 0) return;
        w.set(thing.id, next);
    }
    tell(w, view, drag, thing, Stage::Changed);
}

// "dv.selection": all that a view has selected goes with the finger, in the same step.
class SelectionMover {
public:
    void move(World& w) {
        std::erase_if(carried_, [&](const auto& drag) { return !w.has<SelectionDrag>(Id(drag.first)); });
        for (Id view : all_with<SelectionDrag>(w)) follow(w, view, *w.get<SelectionDrag>(view));
    }

private:
    void follow(World& w, Id view, const SelectionDrag drag) {
        const auto [under_way, begins] = carried_.try_emplace(view.v);
        std::vector<Carried>& things = under_way->second;
        if (begins) {
            things = taken_along(w, view);
            for (const Carried& thing : things) tell(w, view, drag, thing, Stage::Began);
        }
        std::erase_if(things, [&](const Carried& thing) { return lost(w, view, drag, thing); });
        // As a drag of one thing marks it again.
        for (const Carried& thing : things)
            if (thing.limits.runs == RunsOn::Holder && !w.has<Held>(thing.id)) w.set(thing.id, Held{view});
        if (drag.moved) {
            for (const Carried& thing : things) carry(w, view, drag, thing);
            w.write<SelectionDrag>(view)->moved = 0;
        }
        if (drag.stage == Stage::Began) return;
        for (const Carried& thing : things) tell(w, view, drag, thing, drag.stage);
        carried_.erase(under_way);
        w.remove<SelectionDrag>(view);
    }

    // Deleted meanwhile, or another iPad's finger has it.
    static bool lost(World& w, Id view, const SelectionDrag& drag, const Carried& thing) {
        if (!w.alive(thing.id) || !w.has<Placement>(thing.id)) return true;
        if (!held_elsewhere(w, thing.id, view)) return false;
        tell(w, view, drag, thing, Stage::Cancelled);
        return true;
    }

    std::unordered_map<uint64_t, std::vector<Carried>> carried_;
};

// What the touches began for a system that has been switched off since.
void let_go_without_systems(World& w, Id view) {
    if (w.has<LassoLoop>(view) && !w.has_system(kLasso)) w.remove<LassoLoop>(view);
    if (!w.has<SelectionDrag>(view) || w.has_system(kSelection)) return;
    const SelectionDrag drag = *w.get<SelectionDrag>(view);
    for (const Carried& thing : taken_along(w, view)) tell(w, view, drag, thing, Stage::Cancelled);
    w.remove<SelectionDrag>(view);
}

Box2 frame_now(Router& r) {
    World& w = r.world();
    return selection_frame(w, r.viewer(), r.zoom(), [&](Id id) { return w.get<WorldPlacement>(id); });
}

// The line the Pencil draws around things; it is on the view from touch-down until dv.lasso has used it.
class LoopStroke : public Recognizer {
public:
    GestureKind kind() const override { return GestureKind::Custom; }

    bool admit(const Input& down) override {
        World& w = router->world();
        const std::optional<Source> source = source_category(w, down.source);
        if (pointer_ || !is_pointer(down) || !source || !draws_with(router->settings(), *source)) return false;
        if (!w.has_system(kLasso) || !active_tool<Lasso>(w, router->viewer()) || moves_selection(*router, down)) return false;
        pointer_ = down.pointer;
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || in.pointer != pointer_) return;
        if (in.phase == Phase::Down) return begin(in);
        if (in.phase == Phase::Cancel) return drop();
        World& w = router->world();
        if (!w.has<LassoLoop>(router->viewer())) return;
        const Mut<LassoLoop> loop = w.write<LassoLoop>(router->viewer());
        extend(*loop, in.at);
        if (in.phase == Phase::Up) loop->closed = 1;
    }

    void lost(PointerId) override { drop(); }

private:
    void begin(const Input& down) {
        LassoLoop loop;
        loop.count = 2;
        loop.points[0] = loop.points[1] = down.at;
        router->world().set(router->viewer(), loop);
        spacing_ = board_units(kPointSpacing, router->zoom());
        accept(down.pointer);
    }

    // The last point stays under the tip.
    void extend(LassoLoop& loop, Vec2d tip) {
        loop.points[loop.count - 1] = tip;
        if (distance(loop.points[loop.count - 2], tip) < spacing_) return;
        if (loop.count == kMostLoopPoints) thin_out(loop);
        loop.points[loop.count++] = tip;
    }

    void thin_out(LassoLoop& loop) {
        loop.count /= 2;
        for (uint32_t i = 0; i < loop.count; ++i) loop.points[i] = loop.points[2 * i];
        spacing_ *= 2;
    }

    void drop() { router->world().remove<LassoLoop>(router->viewer()); }

    std::optional<PointerId> pointer_;
    double spacing_ = 0;
};

// A finger or the Pencil inside the frame: past the slop, the selection goes with it.
class SelectionPull : public Recognizer {
public:
    GestureKind kind() const override { return GestureKind::Drag; }

    bool admit(const Input& down) override {
        if (pointer_ || !is_pointer(down) || !moves_selection(*router, down)) return false;
        pointer_ = down.pointer;
        down_ = down;
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || in.pointer != pointer_) return;
        if (!pulling_ && in.phase == Phase::Move && past_slop(*router, down_, in)) return begin(in);
        if (!pulling_) return;
        if (in.phase == Phase::Cancel) return finish(Stage::Cancelled);
        pull_to(in);
        if (in.phase == Phase::Up) finish(Stage::Ended);
    }

    void won(PointerId) override { won_ = true; }
    void lost(PointerId) override { finish(Stage::Cancelled); }

private:
    // One finger at a time moves the selection.
    void begin(const Input& in) {
        World& w = router->world();
        if (w.has<SelectionDrag>(router->viewer())) return;
        accept(in.pointer);
        if (!won_) return;
        SelectionDrag drag;
        drag.step = in.step;
        drag.from = down_.at;
        drag.to = in.at;
        w.set(router->viewer(), drag);
        pulling_ = true;
    }

    void pull_to(const Input& in) {
        World& w = router->world();
        const SelectionDrag* drag = w.get<SelectionDrag>(router->viewer());
        if (!drag || (drag->to.x == in.at.x && drag->to.y == in.at.y)) return;
        const Mut<SelectionDrag> next = w.write<SelectionDrag>(router->viewer());
        next->step = in.step;
        next->to = in.at;
        next->moved = 1;
    }

    void finish(Stage how) {
        World& w = router->world();
        if (pulling_ && w.has<SelectionDrag>(router->viewer())) w.write<SelectionDrag>(router->viewer())->stage = how;
        pulling_ = false;
    }

    std::optional<PointerId> pointer_;
    Input down_;
    bool won_ = false, pulling_ = false;
};

// A finger that taps beside the frame, with no other touch and no Pencil down: a closed loop around nothing.
class TapBeside {
public:
    explicit TapBeside(Router& r) : router_(r) {}

    void hear(const Input& in) {
        const std::optional<Source> source = source_category(router_.world(), in.source);
        if (!is_pointer(in) || (source != Source::Finger && source != Source::Pencil)) return;
        if (in.phase == Phase::Down) press(in, *source);
        else if (in.phase == Phase::Move && down_ && past_slop(router_, *down_, in)) down_.reset();
        else if (in.phase == Phase::Up || in.phase == Phase::Cancel) lift(in);
    }

private:
    void press(const Input& down, Source source) {
        touches_.insert(down.pointer);
        down_.reset();
        if (source != Source::Finger || touches_.size() != 1) return;
        const Box2 frame = frame_now(router_);
        if (!frame.empty() && !frame.overlaps({down.at, down.at})) down_ = down;
    }

    void lift(const Input& in) {
        touches_.erase(in.pointer);
        World& w = router_.world();
        const Id view = router_.viewer();
        if (down_ && in.phase == Phase::Up && !w.has<LassoLoop>(view) && w.has_system(kLasso)) {
            LassoLoop nothing;
            nothing.closed = 1;
            w.set(view, nothing);
        }
        down_.reset();
    }

    Router& router_;
    std::set<PointerId> touches_;
    std::optional<Input> down_;
};

} // namespace

Lasso lasso_of(World& w, Id view) {
    if (const Lasso* in_use = active_tool<Lasso>(w, view)) return *in_use;
    for (Handle kid : w.kids(view))
        if (const Lasso* tool = w.get<Lasso>(kid)) return *tool;
    return {};
}

Box2 selection_frame(World& w, Id viewer, double zoom, const PlaceOf& place) {
    if (!w.has_system(kSelection)) return {};
    Box2 frame;
    for (Id id : selected_in(w, viewer))
        each_sized(w, id, [&](Id part, const Bounds&) {
            if (const WorldPlacement* at = place(part)) include(frame, box_of(*at));
        });
    const double margin = board_units(lasso_of(w, viewer).margin, zoom);
    return {{frame.min.x - margin, frame.min.y - margin}, {frame.max.x + margin, frame.max.y + margin}};
}

bool moves_selection(Router& r, const Input& down) {
    World& w = r.world();
    const std::optional<Source> source = source_category(w, down.source);
    if (source != Source::Finger && !(source == Source::Pencil && active_tool<Lasso>(w, r.viewer()))) return false;
    const std::vector<Id> things = selected_in(w, r.viewer());
    return std::any_of(things.begin(), things.end(), [&](Id id) { return may_move(w, id); }) && frame_now(r).overlaps({down.at, down.at});
}

void register_lasso(World& w) {
    w.component<Lasso>(Storage::Sparse);
    w.component<Selected>(Storage::Sparse, kTypeNoSave | kTypeNoCopy);
    w.component<LassoLoop>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
    w.component<SelectionDrag>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
}

void install_lasso(Router& router) {
    const auto pull = [](Router&, Handle) { return std::make_unique<SelectionPull>(); };
    router.recognize("dv.selection.thing", [](World& w) { return w.type<Selected>(); }, pull);
    router.recognize("dv.selection", machines::own_board_type, pull);
    router.recognize("dv.lasso", machines::own_board_type, [](Router&, Handle) { return std::make_unique<LoopStroke>(); });
    router.hook(Hook::Intercept, "dv.selection.tap", [view = router.viewer(), tap = std::make_shared<TapBeside>(router)](World& w, const Input& in) {
        let_go_without_systems(w, view);
        tap->hear(in);
        return Flow::Pass;
    });
    World& w = router.world();
    if (w.in_library(kLasso)) return;
    w.system(kLasso, follow_loops);
    w.system(kSelection, [mover = std::make_shared<SelectionMover>()](World& w) { mover->move(w); });
    w.on_set<ActiveTool>("dv.selection.tool", [](World& w, Id view, const ActiveTool&) {
        if (!active_tool<Lasso>(w, view)) deselect(w, view);
    });
}

} // namespace dv::input
