#pragma once
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

#include "davinci/lib/interact.hpp"
#include "test_world.hpp"

// One iPad's world with the board library, a viewer element and a router, recording the events routing raises.
namespace input_rig {

using namespace dv;
using namespace dv::input;

constexpr uint16_t kIPad = 1;
constexpr uint16_t kOther = 2;

inline Id source_id(Source source, uint64_t instance = 0) {
    return Id(kIPad, (uint64_t(1) << 40) + instance * 100 + uint8_t(source) + 1);
}

inline Input pointer(PointerId id, Phase phase, double x, double y, Source source = Source::Finger) {
    Input in;
    in.kind = Kind::Pointer;
    in.phase = phase;
    in.pointer = id;
    in.source = source_id(source);
    in.at = {x, y};
    in.screen = {float(x), float(y)};
    return in;
}

inline Input key(uint32_t code, Phase phase, Source source = Source::Keyboard) {
    Input in;
    in.kind = Kind::Key;
    in.source = source_id(source);
    in.code = code;
    in.phase = phase;
    return in;
}

// The events of one type raised so far, each with its entity.
template <class E> using Raised = std::vector<std::pair<Id, E>>;

struct Rig {
    std::unique_ptr<World> w = test_world(kIPad, size_t(1) << 30);
    board::Library lib{*w};
    Id root = lib.open();
    Id device;
    Id viewer;
    Id screen;
    std::unique_ptr<Router> router;
    std::vector<std::pair<Id, Input>> raw;
    std::tuple<Raised<Tap>, Raised<DoubleTap>, Raised<LongPress>, Raised<Drag>, Raised<Resize>, Raised<Pinch>, Raised<Rotate>, Raised<Escape>> gestures;
    std::vector<std::pair<Id, Action>> actions;

    Rig() {
        device = w->create(root);
        w->set(device, IPad{});
        for (uint8_t i = 0; i < kSourceCount; ++i) {
            Id part = source_id(Source(i));
            DV_CHECK(w->create_with_id(part, device), "failed to create test input source");
            DV_CHECK(w->add<InputSource>(part), "failed to mark test input source");
            DV_CHECK(w->set(part, InputCategory{Source(i)}), "failed to categorize test input source");
        }
        DV_CHECK(w->set(source_id(Source::Finger), InputBinding{{}, InputBindingTarget::UnderPointer}), "failed to bind test finger");
        DV_CHECK(w->set(source_id(Source::Pencil), InputBinding{{}, InputBindingTarget::UnderPointer}), "failed to bind test Pencil");
        screen = w->create(device);
        w->add<OutputPort>(screen);
        Screen geometry;
        geometry.size = {800, 600};
        w->set(screen, geometry);
        viewer = w->create(device);
        w->set(viewer, ViewState{});
        w->set(screen, ScreenView{viewer});
        w->on<Input>([this](World&, Id id, const Input& in) { raw.push_back({id, in}); });
        std::apply([this](auto&... each) { (record(each), ...); }, gestures);
        w->on<Action>([this](World&, Id id, const Action& a) { actions.push_back({id, a}); });
        settle();
        router = std::make_unique<Router>(*w, lib.picking(), viewer);
        router->on_screen(shown(), 1);
    }
    template <class E> void record(Raised<E>& list) {
        w->on<E>([&list](World&, Id id, const E& e) { list.push_back({id, e}); });
    }
    template <class E> const Raised<E>& raised() const { return std::get<Raised<E>>(gestures); }
    // How many gestures were raised, whatever their type.
    size_t raised_count() const {
        return std::apply([](const auto&... each) { return (each.size() + ...); }, gestures);
    }
    void forget_gestures() {
        std::apply([](auto&... each) { (each.clear(), ...); }, gestures);
    }
    Id box(double x, double y, float width, float height, Id parent = {}, int32_t layer = 0) {
        Id e = w->create(parent ? parent : root);
        Placement p;
        p.pos = {x, y, 0};
        p.layer = layer;
        w->set(e, p);
        w->set(e, Bounds{{0, 0, 0}, {width, height, 0}});
        return e;
    }
    // The root of another machine's tree, as the main node holds it.
    Id other_machine() {
        const Id machine(kOther, 1);
        if (!w->alive(machine)) {
            DV_CHECK(w->create_with_id(machine), "failed to create the other machine's root");
            DV_CHECK(w->set(machine, MachineKey{}), "failed to key the other machine");
        }
        return machine;
    }
    void bind(Id source, InputBindingTarget target, Id element = {}) { w->set(source, InputBinding{element, target}); }
    void bind(Source source, InputBindingTarget target, Id element = {}) { bind(source_id(source), target, element); }
    void raw_input(Id element) { w->set(element, HandlesGestures{HandlesGestures::All}); }
    void handles(Id element, uint32_t gestures) { w->set(element, HandlesGestures{gestures}); }
    void hit_shape(Id element, HitShapeKind kind, Hash128 shape = {}, float threshold = 0) {
        HitShape hit;
        hit.kind = kind;
        hit.shape = shape;
        hit.threshold = threshold;
        w->set(element, hit);
    }
    // Runs a step; the screen then shows the state after it.
    void settle() {
        w->step();
        if (router) router->on_screen(shown(), 1);
    }
    uint64_t shown() const { return w->board_step() - 1; }
    void feed(const Input& in) {
        router->feed(in);
        w->dispatch();
    }
    std::vector<Id> hit(double x, double y, Source s = Source::Finger) {
        std::vector<Id> out;
        for (const Hit& h : lib.picking().at({x, y}, w->board_step(), s, 0)) out.push_back(h.element.id);
        return out;
    }
    std::vector<Phase> raw_phases(Id e) const {
        std::vector<Phase> out;
        for (auto& [id, in] : raw)
            if (id == e && in.kind == Kind::Pointer) out.push_back(in.phase);
        return out;
    }
};


} // namespace input_rig
