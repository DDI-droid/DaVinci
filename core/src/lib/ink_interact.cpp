#include "davinci/lib/ink_interact.hpp"

#include <algorithm>
#include <deque>

#include "davinci/lib/machines.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/payloads.hpp"

namespace dv::ink_input {

using namespace input;

namespace {

constexpr double kNanosPerMilli = 1e6;
// Estimated samples whose settled values may still come.
constexpr size_t kSettleMemory = 1024;

bool is_pointer(const Input& in) { return in.kind == Kind::Pointer && !(in.flags & kPredicted); }

// Which stroke sample each pending estimate belongs to, kept after the stroke's touch lifted.
struct Estimates {
    struct Pending {
        uint64_t key;
        Id stroke;
        uint32_t sample;
    };
    std::deque<Pending> pending;
    void add(uint64_t key, Id stroke, uint32_t sample) {
        pending.push_back({key, stroke, sample});
        if (pending.size() > kSettleMemory) pending.pop_front();
    }
    const Pending* find(uint64_t key) const {
        for (auto it = pending.rbegin(); it != pending.rend(); ++it)
            if (it->key == key) return &*it;
        return nullptr;
    }
};

// Ink starts at touch-down and is deleted if another gesture wins the pointer; it draws while no other tool is active.
class InkStroke : public Recognizer {
public:
    InkStroke(const ink::Brush& brush, std::shared_ptr<Estimates> estimates) : brush_(brush), estimates_(std::move(estimates)) {}
    GestureKind kind() const override { return GestureKind::Ink; }

    bool admit(const Input& down) override {
        World& w = router->world();
        std::optional<Source> category = source_category(w, down.source);
        if (stroke_ || !is_pointer(down) || !category || !draws_with(router->settings(), *category)) return false;
        const ActiveTool* tool = w.get<ActiveTool>(router->viewer());
        const InkTool* ink_tool = active_tool<InkTool>(w, router->viewer());
        if (tool && w.alive(tool->tool) && !ink_tool) return false;
        pointer_ = down.pointer;
        down_ = down;
        const WorldPlacement* placement = w.get<WorldPlacement>(element.id);
        start_ = placement ? to_local(*placement, down.at) : Vec2{float(down.at.x), float(down.at.y)};
        Placement at;
        at.pos = {start_.x, start_.y, 0};
        ink::Pen pen{float(router->zoom()), down.altitude != 0, down.roll != 0};
        stroke_ = ink::begin(w, ink_tool ? ink_tool->brush : brush_, pen, at, element.id);
        add(down);
        return true;
    }

    void event(const Input& in) override {
        if (!is_pointer(in) || in.pointer != pointer_ || !stroke_) return;
        if (in.phase == Phase::Cancel) return erase();
        if (in.phase != Phase::Down) add(in);
        if (in.phase == Phase::Up) ink::end(router->world(), stroke_);
    }

    void lost(PointerId) override { erase(); }

private:
    void add(const Input& in) {
        const WorldPlacement* placement = router->world().get<WorldPlacement>(element.id);
        Vec2 local = placement ? to_local(*placement, in.at) : Vec2{float(in.at.x), float(in.at.y)};
        ink::Sample s{local.x - start_.x, local.y - start_.y, in.pressure, float(double(in.time_ns - down_.time_ns) / kNanosPerMilli),
                      in.altitude, in.azimuth, in.roll};
        ink::add(router->world(), stroke_, std::span<const ink::Sample>(&s, 1));
        if (in.flags & kEstimated) estimates_->add(in.of, stroke_, samples_);
        ++samples_;
    }

    void erase() {
        if (stroke_ && router->world().alive(stroke_)) router->world().destroy(stroke_);
        stroke_ = {};
    }

    ink::Brush brush_;
    std::shared_ptr<Estimates> estimates_;
    PointerId pointer_ = 0;
    Input down_;
    Vec2 start_;
    Id stroke_;
    uint32_t samples_ = 0;
};

// The partial eraser: a cut event on each Erasable entity it reaches, which ink code applies.
class CutEraser : public PathTool {
public:
    using PathTool::PathTool;

protected:
    float tool_radius() override {
        const PartialEraser* p = active_tool<PartialEraser>(router->world(), router->viewer());
        if (p) tool_ = *p;
        return p ? p->radius : -1;
    }

    void apply(Id e, const Erasable& er, const Input& from, const Input& to, double radius) override {
        if (!er.cut) return;
        uint64_t hold = one_touch(e, tool_.writes);
        if (!hold) return;
        Cut c;
        c.step = to.step;
        c.viewer = router->viewer();
        c.from = from.at;
        c.to = to.at;
        c.radius = radius;
        router->raise(e, c);
        holds_.end(hold);
    }

private:
    PartialEraser tool_;
};

template <class T> Router::TypeGetter type_getter() {
    return [](World& w) { return w.type<T>(); };
}

// The eraser's radius in the stroke's own space, never dividing by a vanishing scale.
constexpr float kLeastScale = 1e-6f;

float local_radius(const WorldPlacement& wp, double radius) {
    return float(radius / std::max({std::abs(wp.scale.x), std::abs(wp.scale.y), kLeastScale}));
}

// Reshapes the stroke from its pen samples; false while they are still being read, and one that can't be cut is reported.
bool apply_cut(World& w, Id stroke, const Cut& c) {
    const WorldPlacement* wp = w.get<WorldPlacement>(stroke);
    if (!w.has<ink::Stroke>(stroke) || !wp) return true;
    Payloads::For look(w.payloads(), stroke);
    if (ink::cut(w, stroke, to_local(*wp, c.from), to_local(*wp, c.to), local_radius(*wp, c.radius))) return true;
    if (look.reading()) return false;
    w.report("ink: stroke %llx was not cut: it is still being drawn or its samples are not here", (unsigned long long)stroke.v);
    return true;
}

using Cuts = std::deque<std::pair<Id, Cut>>;

// Cuts are applied in the order they came, so one waits for its stroke's samples and for the cuts before it.
void cut_in_order(World& w, const std::shared_ptr<Cuts>& cuts, Id stroke, const Cut& c) {
    constexpr const char* kWaiting = "dv.ink.cut.waiting";
    if (cuts->empty() && apply_cut(w, stroke, c)) return;
    cuts->push_back({stroke, c});
    if (w.has_system(kWaiting)) return;
    const auto apply = [cuts](World& w) {
        while (!cuts->empty() && apply_cut(w, cuts->front().first, cuts->front().second)) cuts->pop_front();
        if (!cuts->empty()) w.still_due();
    };
    w.system(kWaiting, apply, once());
}

// Ink's own use of a settled value: the sample takes it while it waits unsealed.
void settle_ink(World& w, Id stroke, uint32_t sample, const Input& settled) {
    ink::settle_sample(w, stroke, sample, settled.pressure, settled.altitude, settled.azimuth, settled.roll);
}

} // namespace

void register_types(World& w) {
    w.component<InkTool>(Storage::Sparse);
    w.component<PartialEraser>(Storage::Sparse);
    w.component<Cut>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
}

void register_hits(Picking& picking) {
    picking.hit_shape(type_getter<ink::Stroke>(),
                      [](World& w, Id id, Vec2 local, float tolerance) { return outline_hit(ink::outline(w, id), local, tolerance); });
}

void install(Router& router, Holds& holds, Settings settings) {
    auto estimates = std::make_shared<Estimates>();
    router.recognize("dv.ink", type_getter<Inkable>(),
                     [brush = settings.brush, estimates](Router&, Handle) { return std::make_unique<InkStroke>(brush, estimates); });
    router.recognize("dv.ink.cut", machines::own_board_type, [&holds](Router&, Handle) { return std::make_unique<CutEraser>(holds); });
    World& w = router.world();
    if (!w.has_observer("dv.ink.cut.apply"))
        w.on<Cut>("dv.ink.cut.apply", [cuts = std::make_shared<Cuts>()](World& w, Id stroke, const Cut& c) { cut_in_order(w, cuts, stroke, c); });
    SettleFn settle = settings.settle ? settings.settle : SettleFn(settle_ink);
    router.hook(Hook::Intercept, "dv.ink.settle", [estimates, settle](World& w, const Input& in) {
        if (in.kind != Kind::Settle) return Flow::Pass;
        if (const Estimates::Pending* p = estimates->find(in.of))
            if (w.alive(p->stroke)) settle(w, p->stroke, p->sample, in);
        return Flow::Pass;
    });
}

} // namespace dv::ink_input
