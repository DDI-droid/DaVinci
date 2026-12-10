#include "pen.hpp"

#include <linux/input-event-codes.h>

#include <algorithm>

namespace dv::compositor {

namespace display = dv::process::display;

namespace {

constexpr const char* kTabletName = "davinci-pencil";
const wlr_tablet_impl kTabletImpl = {kTabletName};
constexpr double kMaxTilt = 90.0;

struct ButtonCode {
    uint32_t bit;
    uint32_t code;
};
constexpr ButtonCode kButtons[] = {{display::kPenBarrel, BTN_STYLUS}, {display::kPenBarrel2, BTN_STYLUS2}};

bool is_near(const display::Pen& p) { return (p.flags & (display::kPenNear | display::kPenDown)) != 0; }
bool is_down(const display::Pen& p) { return (p.flags & display::kPenDown) != 0; }
zwp_tablet_pad_v2_button_state button_state(bool pressed) {
    return pressed ? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED : ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED;
}

display::Pen in_range(display::Pen p) {
    p.pressure = std::clamp(p.pressure, 0.0, 1.0);
    p.distance = std::clamp(p.distance, 0.0, 1.0);
    p.tilt_x = std::clamp(p.tilt_x, -kMaxTilt, kMaxTilt);
    p.tilt_y = std::clamp(p.tilt_y, -kMaxTilt, kMaxTilt);
    return p;
}

} // namespace

bool Pen::start(Server& server, Pointer& pointer) {
    server_ = &server;
    pointer_ = &pointer;
    manager_ = wlr_tablet_v2_create(server.display);
    if (!manager_) return false;
    wlr_tablet_init(&tablet_, &kTabletImpl, kTabletName);
    tablet_ready_ = true;
    tablet_v2_ = wlr_tablet_create(manager_, server.seat, &tablet_.base);
    return tablet_v2_ && make_tool(pen_, WLR_TABLET_TOOL_TYPE_PEN) && make_tool(eraser_, WLR_TABLET_TOOL_TYPE_ERASER);
}

bool Pen::make_tool(Tool& tool, wlr_tablet_tool_type type) {
    tool.tool.type = type;
    tool.tool.pressure = tool.tool.tilt = tool.tool.distance = tool.tool.rotation = true;
    wl_signal_init(&tool.tool.events.destroy);
    tool.v2 = wlr_tablet_tool_create(manager_, server_->seat, &tool.tool);
    return tool.v2 != nullptr;
}

// The tools and the tablet go before the seat they were announced on.
void Pen::stop() {
    for (Tool* tool : {&pen_, &eraser_}) {
        if (tool->v2) wl_signal_emit_mutable(&tool->tool.events.destroy, &tool->tool);
        tool->v2 = nullptr;
    }
    if (tablet_ready_) wlr_tablet_finish(&tablet_);
    tablet_ready_ = false;
    current_ = nullptr;
}

void Pen::update(const display::Pen& message) {
    display::Pen p = in_range(message);
    Tool& tool = (p.flags & display::kPenEraser) ? eraser_ : pen_;
    if (current_ && (current_ != &tool || !is_near(p))) end(p.time_ms);
    if (current_ && !is_down(p) && !is_down(last_)) {
        double sx = 0, sy = 0;
        wlr_surface* under = server_->surface_at(p.x, p.y, sx, sy);
        wlr_surface* held = emulating_ ? server_->seat->pointer_state.focused_surface : current_->v2->focused_surface;
        if (under != held) end(p.time_ms);
    }
    if (!is_near(p)) return;
    bool fresh = current_ == nullptr;
    if (fresh) begin(tool, p);
    if (emulating_) send_pointer(p);
    else send_tablet(p, fresh);
    last_ = p;
}

// The pen comes near: the surface under it decides between tablet events and pointer events.
void Pen::begin(Tool& tool, const display::Pen& p) {
    current_ = &tool;
    last_ = display::Pen{};
    double sx = 0, sy = 0;
    wlr_surface* surface = server_->surface_at(p.x, p.y, sx, sy);
    emulating_ = !surface || !wlr_surface_accepts_tablet_v2(surface, tablet_v2_);
    if (emulating_) return;
    origin_x_ = p.x - sx;
    origin_y_ = p.y - sy;
    wlr_tablet_v2_tablet_tool_notify_proximity_in(tool.v2, tablet_v2_, surface);
}

void Pen::end(uint32_t time_ms) {
    if (emulating_) {
        if (is_down(last_)) pointer_->press(BTN_LEFT, false, time_ms);
        if (last_.buttons) pointer_->press(BTN_RIGHT, false, time_ms);
    } else {
        wlr_tablet_v2_tablet_tool* v2 = current_->v2;
        for (const auto& b : kButtons) {
            if (last_.buttons & b.bit) wlr_tablet_v2_tablet_tool_notify_button(v2, b.code, button_state(false));
        }
        if (is_down(last_)) wlr_tablet_v2_tablet_tool_notify_up(v2);
        wlr_tablet_v2_tablet_tool_notify_proximity_out(v2);
    }
    current_ = nullptr;
    last_ = display::Pen{};
}

// Only what changed since the last state goes to the app.
void Pen::send_tablet(const display::Pen& p, bool fresh) {
    wlr_tablet_v2_tablet_tool* v2 = current_->v2;
    if (fresh || p.x != last_.x || p.y != last_.y) wlr_tablet_v2_tablet_tool_notify_motion(v2, p.x - origin_x_, p.y - origin_y_);
    if (p.pressure != last_.pressure) wlr_tablet_v2_tablet_tool_notify_pressure(v2, p.pressure);
    if (p.distance != last_.distance) wlr_tablet_v2_tablet_tool_notify_distance(v2, p.distance);
    if (p.tilt_x != last_.tilt_x || p.tilt_y != last_.tilt_y) wlr_tablet_v2_tablet_tool_notify_tilt(v2, p.tilt_x, p.tilt_y);
    if (p.rotation != last_.rotation) wlr_tablet_v2_tablet_tool_notify_rotation(v2, p.rotation);
    for (const auto& b : kButtons) {
        bool pressed = p.buttons & b.bit;
        if (pressed != bool(last_.buttons & b.bit)) wlr_tablet_v2_tablet_tool_notify_button(v2, b.code, button_state(pressed));
    }
    if (is_down(p) && !is_down(last_)) wlr_tablet_v2_tablet_tool_notify_down(v2);
    if (!is_down(p) && is_down(last_)) wlr_tablet_v2_tablet_tool_notify_up(v2);
}

// The tip is the left button and any barrel button the right one.
void Pen::send_pointer(const display::Pen& p) {
    pointer_->move(p.x, p.y, p.time_ms);
    if (is_down(p) != is_down(last_)) pointer_->press(BTN_LEFT, is_down(p), p.time_ms);
    if ((p.buttons != 0) != (last_.buttons != 0)) pointer_->press(BTN_RIGHT, p.buttons != 0, p.time_ms);
}

} // namespace dv::compositor
