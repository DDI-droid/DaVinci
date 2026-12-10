#include "pointer.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace dv::compositor {

namespace display = dv::process::display;

namespace {
constexpr uint64_t kMicrosPerMilli = 1000;
} // namespace

bool Pointer::start(Server& server) {
    server_ = &server;
    relative_ = wlr_relative_pointer_manager_v1_create(server.display);
    constraints_ = wlr_pointer_constraints_v1_create(server.display);
    if (!relative_ || !constraints_) return false;
    bind<&Pointer::on_new_constraint>(new_constraint_, &constraints_->events.new_constraint, this);
    bind<&Pointer::on_focus_change>(focus_change_, &server.seat->pointer_state.events.focus_change, this);
    return true;
}

void Pointer::stop() {
    watched_.clear();
    active_ = nullptr;
    new_constraint_.disconnect();
    focus_change_.disconnect();
}

bool Pointer::locked() const { return active_ && active_->type == WLR_POINTER_CONSTRAINT_V1_LOCKED; }

void Pointer::motion(const display::PointerMotion& m) { move(m.x, m.y, m.time_ms); }

// A locked pointer stays put; apps reading raw motion get the distance moved, as from any mouse.
void Pointer::move(double x, double y, uint32_t time_ms) {
    if (locked()) return;
    double nx = std::clamp(x, 0.0, std::nextafter(double(server_->width), 0.0));
    double ny = std::clamp(y, 0.0, std::nextafter(double(server_->height), 0.0));
    bool held = confine(nx, ny);
    double dx = nx - x_, dy = ny - y_;
    place(nx, ny, time_ms);
    if (dx != 0 || dy != 0) {
        wlr_relative_pointer_manager_v1_send_relative_motion(relative_, server_->seat, uint64_t(time_ms) * kMicrosPerMilli, dx, dy,
                                                             dx, dy);
    }
    wlr_seat_pointer_notify_frame(server_->seat);
    if (held) report();
}

void Pointer::relative(const display::PointerRelative& r) {
    wlr_relative_pointer_manager_v1_send_relative_motion(relative_, server_->seat, r.time_us, r.dx, r.dy, r.dx_raw, r.dy_raw);
    wlr_seat_pointer_notify_frame(server_->seat);
}

void Pointer::button(const display::PointerButton& b) { press(b.button, b.pressed != 0, b.time_ms); }

void Pointer::press(uint32_t button, bool pressed, uint32_t time_ms) {
    wlr_seat_pointer_notify_button(server_->seat, time_ms, button,
                                   pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
    wlr_seat_pointer_notify_frame(server_->seat);
}

// Each axis that moved goes out; a finger scroll of zero distance stops both.
void Pointer::axis(const display::PointerAxis& a) {
    if (a.source != display::AxisSource::Wheel && a.source != display::AxisSource::Finger &&
        a.source != display::AxisSource::Continuous) {
        return;
    }
    auto source = static_cast<wl_pointer_axis_source>(a.source);
    bool stop = a.source == display::AxisSource::Finger && a.dx == 0 && a.dy == 0;
    auto send = [&](wl_pointer_axis axis, double value, int32_t steps120) {
        if (value == 0 && !stop) return;
        wlr_seat_pointer_notify_axis(server_->seat, a.time_ms, axis, value, steps120, source,
                                     WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
    };
    send(WL_POINTER_AXIS_VERTICAL_SCROLL, a.dy, a.steps120_y);
    send(WL_POINTER_AXIS_HORIZONTAL_SCROLL, a.dx, a.steps120_x);
    wlr_seat_pointer_notify_frame(server_->seat);
}

void Pointer::place(double x, double y, uint32_t time_ms) {
    x_ = x;
    y_ = y;
    double sx = 0, sy = 0;
    wlr_surface* surface = server_->surface_at(x, y, sx, sy);
    if (!surface) {
        wlr_seat_pointer_notify_clear_focus(server_->seat);
        return;
    }
    origin_x_ = x - sx;
    origin_y_ = y - sy;
    wlr_seat_pointer_notify_enter(server_->seat, surface, sx, sy);
    wlr_seat_pointer_notify_motion(server_->seat, time_ms, sx, sy);
}

// Keeps a confined pointer inside its region; true when that moved the point.
bool Pointer::confine(double& x, double& y) const {
    if (!active_ || active_->type != WLR_POINTER_CONSTRAINT_V1_CONFINED) return false;
    double to_x = x - origin_x_, to_y = y - origin_y_;
    double sx = 0, sy = 0;
    if (!wlr_region_confine(&active_->region, x_ - origin_x_, y_ - origin_y_, to_x, to_y, &sx, &sy)) return false;
    x = origin_x_ + sx;
    y = origin_y_ + sy;
    return sx != to_x || sy != to_y;
}

void Pointer::on_new_constraint(wlr_pointer_constraint_v1* constraint) {
    auto watched = std::make_unique<Watched>();
    watched->owner = this;
    watched->constraint = constraint;
    bind<&Watched::on_region>(watched->region, &constraint->events.set_region, watched.get());
    bind<&Watched::on_destroy>(watched->destroy, &constraint->events.destroy, watched.get());
    watched_.push_back(std::move(watched));
    if (constraint->surface == server_->seat->pointer_state.focused_surface) activate(constraint);
}

void Pointer::on_focus_change(wlr_seat_pointer_focus_change_event* event) {
    wlr_surface* surface = event->new_surface;
    activate(surface ? wlr_pointer_constraints_v1_constraint_for_surface(constraints_, surface, server_->seat) : nullptr);
}

void Pointer::on_region(wlr_pointer_constraint_v1* constraint) {
    if (constraint == active_ && bring_inside()) report();
}

void Pointer::on_constraint_gone(Watched* watched) {
    wlr_pointer_constraint_v1* constraint = watched->constraint;
    if (active_ == constraint) {
        active_ = nullptr;
        follow_hint(constraint);
        report();
    }
    watched_.remove_if([&](const std::unique_ptr<Watched>& w) { return w.get() == watched; });
}

// One constraint is active at a time: the one on the surface under the pointer.
void Pointer::activate(wlr_pointer_constraint_v1* constraint) {
    if (active_ == constraint) return;
    if (wlr_pointer_constraint_v1* old = std::exchange(active_, nullptr)) release(old);
    active_ = constraint;
    if (constraint) {
        wlr_pointer_constraint_v1_send_activated(constraint);
        bring_inside();
    }
    report();
}

void Pointer::release(wlr_pointer_constraint_v1* constraint) {
    follow_hint(constraint);
    wlr_pointer_constraint_v1_send_deactivated(constraint);
}

// A lock ends where the app hinted the cursor should be, while its surface still has the pointer.
void Pointer::follow_hint(wlr_pointer_constraint_v1* constraint) {
    const auto& hint = constraint->current.cursor_hint;
    bool on_surface = server_->seat->pointer_state.focused_surface == constraint->surface;
    if (constraint->type != WLR_POINTER_CONSTRAINT_V1_LOCKED || !hint.enabled || !on_surface) return;
    x_ = origin_x_ + hint.x;
    y_ = origin_y_ + hint.y;
    wlr_seat_pointer_warp(server_->seat, hint.x, hint.y);
}

// A confined pointer outside its region moves to the middle of the region's first rectangle.
bool Pointer::bring_inside() {
    if (!active_ || active_->type != WLR_POINTER_CONSTRAINT_V1_CONFINED) return false;
    double sx = x_ - origin_x_, sy = y_ - origin_y_;
    if (pixman_region32_contains_point(&active_->region, int(std::floor(sx)), int(std::floor(sy)), nullptr)) return false;
    int count = 0;
    const pixman_box32_t* boxes = pixman_region32_rectangles(&active_->region, &count);
    if (count == 0) return false;
    place(origin_x_ + (boxes[0].x1 + boxes[0].x2) / 2.0, origin_y_ + (boxes[0].y1 + boxes[0].y2) / 2.0, now_ms());
    wlr_seat_pointer_notify_frame(server_->seat);
    return true;
}

void Pointer::report() {
    display::PointerState state;
    if (active_) {
        state.constraint = active_->type == WLR_POINTER_CONSTRAINT_V1_LOCKED ? display::Constraint::Locked
                                                                            : display::Constraint::Confined;
    }
    state.x = x_;
    state.y = y_;
    server_->channel.send(state);
}

} // namespace dv::compositor
