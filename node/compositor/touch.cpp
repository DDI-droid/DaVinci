#include "touch.hpp"

namespace dv::compositor {

namespace display = dv::process::display;

void Touch::contact(const display::Touch& t) {
    auto known = origins_.find(t.id);
    switch (t.phase) {
    case display::TouchPhase::Down:
        if (known == origins_.end()) down(t);
        break;
    case display::TouchPhase::Move:
        if (known != origins_.end()) {
            wlr_seat_touch_notify_motion(server_->seat, t.time_ms, t.id, t.x - known->second.x, t.y - known->second.y);
        }
        break;
    case display::TouchPhase::Up:
        if (known != origins_.end()) {
            wlr_seat_touch_notify_up(server_->seat, t.time_ms, t.id);
            origins_.erase(known);
        }
        break;
    case display::TouchPhase::Cancel:
        if (known != origins_.end()) cancel(t.id);
        break;
    default:
        return;
    }
    if (!t.more) wlr_seat_touch_notify_frame(server_->seat);
}

void Touch::down(const display::Touch& t) {
    double sx = 0, sy = 0;
    wlr_surface* surface = server_->surface_at(t.x, t.y, sx, sy);
    if (!surface) return;
    wlr_seat_touch_notify_down(server_->seat, surface, t.time_ms, t.id, sx, sy);
    origins_[t.id] = {t.x - sx, t.y - sy};
}

// A cancel ends every contact of that app, as wl_touch.cancel does.
void Touch::cancel(int32_t id) {
    wlr_touch_point* point = wlr_seat_touch_get_point(server_->seat, id);
    if (point && point->client) wlr_seat_touch_notify_cancel(server_->seat, point->client);
    std::erase_if(origins_, [&](const auto& entry) { return !wlr_seat_touch_get_point(server_->seat, entry.first); });
    origins_.erase(id);
}

} // namespace dv::compositor
