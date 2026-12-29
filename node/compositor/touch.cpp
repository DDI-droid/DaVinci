#include "touch.hpp"

#include <linux/input-event-codes.h>

#include <utility>

namespace dv::compositor {

namespace display = dv::process::display;

namespace {
// How long the button waits for a second finger, which would make it a scroll.
constexpr int kSecondFingerMs = 40;
} // namespace

bool Touch::start(Server& server, Pointer& pointer) {
    server_ = &server;
    pointer_ = &pointer;
    second_finger_ = wl_event_loop_add_timer(server.loop, [](void* self) {
        static_cast<Touch*>(self)->press();
        return 0;
    }, this);
    return second_finger_ != nullptr;
}

void Touch::stop() {
    if (second_finger_) wl_event_source_remove(second_finger_);
    second_finger_ = nullptr;
}

void Touch::contact(const display::Touch& t) {
    if (t.phase == display::TouchPhase::Down) down(t);
    else if (fingers_.contains(t.id)) mouse_change(t);
    else if (origins_.contains(t.id)) change(t);
    if (!t.more) wlr_seat_touch_notify_frame(server_->seat);
}

void Touch::down(const display::Touch& t) {
    if (fingers_.contains(t.id) || origins_.contains(t.id)) return;
    double sx = 0, sy = 0;
    wlr_surface* surface = server_->surface_at(t.x, t.y, sx, sy);
    if (!surface) return;
    if (t.as == display::TouchAs::Mouse || (t.as == display::TouchAs::Either && !wlr_surface_accepts_touch(surface, server_->seat))) return mouse_down(t);
    wlr_seat_touch_notify_down(server_->seat, surface, t.time_ms, t.id, sx, sy);
    origins_[t.id] = {t.x - sx, t.y - sy};
}

void Touch::change(const display::Touch& t) {
    const Point origin = origins_[t.id];
    if (t.phase == display::TouchPhase::Move) {
        wlr_seat_touch_notify_motion(server_->seat, t.time_ms, t.id, t.x - origin.x, t.y - origin.y);
    } else if (t.phase == display::TouchPhase::Up) {
        wlr_seat_touch_notify_up(server_->seat, t.time_ms, t.id);
        origins_.erase(t.id);
    } else if (t.phase == display::TouchPhase::Cancel) {
        cancel(t.id);
    }
}

// A cancel ends every contact of that app, as wl_touch.cancel does.
void Touch::cancel(int32_t id) {
    wlr_touch_point* point = wlr_seat_touch_get_point(server_->seat, id);
    if (point && point->client) wlr_seat_touch_notify_cancel(server_->seat, point->client);
    std::erase_if(origins_, [&](const auto& entry) { return !wlr_seat_touch_get_point(server_->seat, entry.first); });
    origins_.erase(id);
}

void Touch::mouse_down(const display::Touch& t) {
    fingers_[t.id] = {t.x, t.y};
    early_.clear();
    if (mouse_ == Mouse::Free) {
        mouse_ = Mouse::Waits;
        came_ms_ = t.time_ms;
        pointer_->move(t.x, t.y, t.time_ms);
        wl_event_source_timer_update(second_finger_, kSecondFingerMs);
    } else {
        if (mouse_ == Mouse::Pressed) pointer_->press(BTN_LEFT, false, t.time_ms);
        mouse_ = Mouse::Scrolls;
    }
}

void Touch::mouse_change(const display::Touch& t) {
    Point& finger = fingers_[t.id];
    display::PointerAxis scroll;
    scroll.time_ms = t.time_ms;
    scroll.source = display::AxisSource::Finger;
    const auto fingers = double(fingers_.size());
    const bool scrolls = mouse_ == Mouse::Scrolls && fingers > 1;
    if (t.phase == display::TouchPhase::Move) {
        scroll.dx = (finger.x - t.x) / fingers;
        scroll.dy = (finger.y - t.y) / fingers;
        finger = {t.x, t.y};
        if (mouse_ == Mouse::Waits) early_.push_back(t);
        if (mouse_ == Mouse::Pressed) pointer_->move(t.x, t.y, t.time_ms);
        if (scrolls && (scroll.dx != 0 || scroll.dy != 0)) pointer_->axis(scroll);
        return;
    }
    if (t.phase == display::TouchPhase::Up) press();
    if (mouse_ == Mouse::Pressed) pointer_->press(BTN_LEFT, false, t.time_ms);
    fingers_.erase(t.id);
    // A scroll of no distance ends it.
    if (scrolls && fingers_.size() == 1) pointer_->axis(scroll);
    if (fingers_.empty()) mouse_ = Mouse::Free;
}

// When and where the finger came down, and then along every place it was at since.
void Touch::press() {
    if (mouse_ != Mouse::Waits) return;
    mouse_ = Mouse::Pressed;
    pointer_->press(BTN_LEFT, true, came_ms_);
    for (const display::Touch& t : std::exchange(early_, {})) pointer_->move(t.x, t.y, t.time_ms);
}

} // namespace dv::compositor
