#pragma once
#include <functional>

#include "davinci/process/display.hpp"
#include "hook.hpp"
#include "server.hpp"

namespace dv::compositor {

// The cursor is drawn on the iPad: the compositor sends the picture of the one that the app under the pointer sets, and an arrow before that.
class Cursor {
public:
    bool start(Server& server);
    // Only until any cursor has gone out, be it this one or the app's own.
    void send_arrow();
    void stop();

private:
    void on_set_cursor(wlr_seat_pointer_request_set_cursor_event* event);
    void on_set_shape(wlr_cursor_shape_manager_v1_request_set_shape_event* event);
    void on_commit();
    void on_surface_gone();
    void follow(wlr_surface* surface, int32_t hotspot_x, int32_t hotspot_y);
    void send_image();
    void send_shape(const char* name);
    void send_picture(const process::display::Cursor& c, const std::function<bool(void* pixels)>& fill);
    void send(const process::display::Cursor& c, int fd = -1);

    Server* server_ = nullptr;
    wlr_cursor_shape_manager_v1* shapes_ = nullptr;
    wlr_xcursor_theme* theme_ = nullptr;
    wlr_surface* surface_ = nullptr; // the app's cursor surface, if it set one
    int32_t hotspot_x_ = 0, hotspot_y_ = 0;
    bool sent_ = false;
    Hook set_cursor_, set_shape_, commit_, surface_gone_;
};

} // namespace dv::compositor
