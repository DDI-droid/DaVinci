#pragma once
#include "davinci/process/display.hpp"
#include "pointer.hpp"
#include "server.hpp"

namespace dv::compositor {

// The Pencil as a tablet-v2 pen and eraser; over an app without tablet support it drives the pointer, as sway does.
class Pen {
public:
    bool start(Server& server, Pointer& pointer);
    void stop();
    void update(const process::display::Pen& p);

private:
    struct Tool {
        wlr_tablet_tool tool{};
        wlr_tablet_v2_tablet_tool* v2 = nullptr;
    };

    bool make_tool(Tool& tool, wlr_tablet_tool_type type);
    void begin(Tool& tool, const process::display::Pen& p);
    void end(uint32_t time_ms);
    void send_tablet(const process::display::Pen& p, bool fresh);
    void send_pointer(const process::display::Pen& p);

    Server* server_ = nullptr;
    Pointer* pointer_ = nullptr;
    wlr_tablet_manager_v2* manager_ = nullptr;
    wlr_tablet tablet_{};
    bool tablet_ready_ = false;
    wlr_tablet_v2_tablet* tablet_v2_ = nullptr;
    Tool pen_, eraser_;
    Tool* current_ = nullptr; // the tool near the surface
    bool emulating_ = false;  // the app under the pen takes pointer input only
    double origin_x_ = 0, origin_y_ = 0;
    process::display::Pen last_{};
};

} // namespace dv::compositor
