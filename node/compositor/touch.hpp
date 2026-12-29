#pragma once
#include <map>
#include <vector>

#include "davinci/process/display.hpp"
#include "pointer.hpp"
#include "server.hpp"

namespace dv::compositor {

// The fingers: touches for an app that listens for touch, each with the surface it went down on until it lifts, and otherwise the app's mouse.
class Touch {
public:
    bool start(Server& server, Pointer& pointer);
    void stop();
    void contact(const process::display::Touch& t);

private:
    struct Point {
        double x = 0, y = 0;
    };
    // One finger moves the mouse and holds its left button, unless a second one comes at once: two scroll.
    enum class Mouse { Free, Waits, Pressed, Scrolls };

    void down(const process::display::Touch& t);
    void change(const process::display::Touch& t);
    void cancel(int32_t id);
    void mouse_down(const process::display::Touch& t);
    void mouse_change(const process::display::Touch& t);
    void press();

    Server* server_ = nullptr;
    Pointer* pointer_ = nullptr;
    std::map<int32_t, Point> origins_; // each touch's surface top left
    std::map<int32_t, Point> fingers_; // where those are that are the mouse
    Mouse mouse_ = Mouse::Free;
    uint32_t came_ms_ = 0;
    std::vector<process::display::Touch> early_; // the finger's moves since, while the button waits
    wl_event_source* second_finger_ = nullptr;
};

} // namespace dv::compositor
