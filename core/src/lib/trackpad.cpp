#include "davinci/lib/trackpad.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"

namespace dv::input {

namespace {

using process::TouchMode;
using process::WindowCursor;

constexpr const char* kCursor = "dv.cursor";
constexpr int32_t kOnTop = std::numeric_limits<int32_t>::max();
constexpr uint32_t kChannels = 4;

struct Window {
    TouchMode mode;
    WorldPlacement placed;
    Bounds covers;
};

// Only a window on the board, in trackpad mode, whose fingers have a wire to its program.
std::optional<Window> trackpad(World& w, Id window) {
    if (!w.alive(window) || !w.has<SendTo<Input>>(window)) return std::nullopt;
    const TouchMode* mode = w.get<TouchMode>(window);
    const WorldPlacement* placed = w.get<WorldPlacement>(window);
    const Bounds* covers = w.get<Bounds>(window);
    if (!mode || mode->as != process::TouchAs::Trackpad || !placed || !covers) return std::nullopt;
    return Window{*mode, *placed, *covers};
}

std::vector<std::pair<Id, CursorPlace>> cursors(World& w) {
    std::vector<std::pair<Id, CursorPlace>> all;
    w.query<const CursorPlace>().each([&](Id id, const CursorPlace& c) { all.push_back({id, c}); });
    return all;
}

Id cursor_of(World& w, Id window) {
    for (const auto& [cursor, c] : cursors(w))
        if (c.window == window) return cursor;
    return {};
}

void show_only(World& w, Id window) {
    for (auto& [cursor, c] : cursors(w)) {
        c.shown = c.window == window;
        w.set(cursor, c);
    }
}

// In the middle of its window; it is never saved, and an outline without points is never hit.
void make_cursor(World& w, Id window, const Bounds& covers) {
    const WindowCursor* program = w.get<WindowCursor>(window);
    CursorPlace c;
    c.window = window;
    c.at = {(covers.min.x + covers.max.x) / 2, (covers.min.y + covers.max.y) / 2};
    c.moves = program ? program->moves : 0;
    HitShape nowhere;
    nowhere.kind = HitShapeKind::Custom;
    nowhere.shape = w.payloads().put("", 0, w.step_number());
    w.create({}, c, nowhere, save::NotSaved{});
}

// One finger moves the window's cursor. Two scroll, and then it stays until all have lifted.
class Trackpad : public Recognizer {
public:
    GestureKind kind() const override { return GestureKind::Custom; }
    bool alongside() const override { return true; }

    bool admit(const Input& down) override {
        World& w = router->world();
        const auto window = trackpad(w, element.id);
        if (!window || source_category(w, down.source) != Source::Finger) return false;
        if (!cursor_of(w, element.id)) make_cursor(w, element.id, window->covers);
        show_only(w, element.id);
        scrolls_ = !fingers_.empty();
        fingers_[down.pointer] = down.at;
        return true;
    }
    void event(const Input& in) override {
        const auto finger = fingers_.find(in.pointer);
        if (in.kind != Kind::Pointer || finger == fingers_.end()) return;
        move(std::exchange(finger->second, in.at), in.at);
        if (in.phase == Phase::Up || in.phase == Phase::Cancel) fingers_.erase(finger);
    }
    void lost(PointerId pointer) override { fingers_.erase(pointer); }

private:
    void move(Vec2d from, Vec2d to) {
        World& w = router->world();
        const auto window = trackpad(w, element.id);
        const Id cursor = cursor_of(w, element.id);
        if (!window || !cursor) return;
        CursorPlace c = *w.get<CursorPlace>(cursor);
        const float speed = scrolls_ ? 1.f : window->mode.speed;
        c.moved = {float(to.x - from.x) * speed, float(to.y - from.y) * speed};
        const WindowCursor* program = w.get<WindowCursor>(element.id);
        if (!scrolls_ && !(program && program->locked)) {
            const Vec2 a = to_local(window->placed, from), b = to_local(window->placed, to);
            const Bounds& covers = window->covers;
            c.at = {std::clamp(c.at.x + (b.x - a.x) * speed, covers.min.x, covers.max.x), std::clamp(c.at.y + (b.y - a.y) * speed, covers.min.y, covers.max.y)};
        }
        w.set(cursor, c);
    }

    // Where on the board each was last.
    std::map<PointerId, Vec2d> fingers_;
    bool scrolls_ = false;
};

template <class T> void put(World& w, Id id, const T& value) {
    const T* had = w.get<T>(id);
    if (!had || std::memcmp(had, &value, sizeof(T)) != 0) w.set(id, value);
}

void draw(World& w, Id cursor, const CursorPlace& c, const WorldPlacement& window, const WindowCursor& program) {
    Placement in_window;
    in_window.pos = {c.at.x - program.hot_spot.x, c.at.y - program.hot_spot.y, 0};
    in_window.scale = {program.pixel.x, program.pixel.y, 1};
    const WorldPlacement at = compose(window, in_window);
    const Placement* had = w.get<Placement>(cursor);
    Placement now = had ? *had : Placement{};
    now.pos = at.pos;
    now.rot = at.rot;
    now.scale = at.scale;
    now.layer = kOnTop;
    put(w, cursor, now);
    put(w, cursor, image::Image{program.picture, program.width, program.height, kChannels, 0});
}

// "dv.cursor": each cursor goes where its program puts it, and goes once its window is no trackpad any more; the one of the window touched last is drawn, unless the program hears only another iPad.
void follow_cursors(World& w) {
    for (auto& [cursor, c] : cursors(w)) {
        const auto window = trackpad(w, c.window);
        if (!window) {
            w.destroy(cursor);
            continue;
        }
        const WindowCursor* said = w.get<WindowCursor>(c.window);
        const WindowCursor program = said ? *said : WindowCursor{};
        if (said && program.moves != c.moves) {
            // A program that has started anew has moved it nowhere yet.
            if (program.moves) c.at = program.moved_to;
            c.moves = program.moves;
            w.set(cursor, c);
        }
        const Id heard = process::in_control(w, c.window);
        const bool mine = !heard || heard == machines::machine_of(w, c.window);
        if (mine && c.shown && program.picture && !program.locked) draw(w, cursor, c, window->placed, program);
        else w.remove<image::Image>(cursor);
    }
}

} // namespace

void register_trackpad(World& w) {
    w.type<TouchMode>();
    w.type<process::ControlledBy>();
    w.component<WindowCursor>(Storage::Sparse, kTypeNoSave | kTypeNoCopy);
    w.component<CursorPlace>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
}

void install_trackpad(Router& router) {
    router.recognize("dv.trackpad", [](World& w) { return w.type<TouchMode>(); }, [](Router&, Handle) { return std::make_unique<Trackpad>(); });
    World& w = router.world();
    if (!w.in_library(kCursor)) w.system(kCursor, follow_cursors);
}

Input on_trackpad(World& w, Id window, Input in) {
    const auto on = in.kind == Kind::Pointer && source_category(w, in.source) == Source::Finger ? trackpad(w, window) : std::nullopt;
    const Id cursor = on ? cursor_of(w, window) : Id{};
    if (!cursor) return in;
    const CursorPlace& c = *w.get<CursorPlace>(cursor);
    Placement in_window;
    in_window.pos = {c.at.x, c.at.y, 0};
    const Vec3d at = compose(on->placed, in_window).pos;
    in.at = {at.x, at.y};
    in.delta = in.phase == Phase::Cancel ? Vec2{} : c.moved;
    return in;
}

} // namespace dv::input
