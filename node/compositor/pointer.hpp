#pragma once
#include <list>
#include <memory>

#include "davinci/process/display.hpp"
#include "hook.hpp"
#include "server.hpp"

namespace dv::compositor {

// The seat's pointer: absolute motion, raw motion for games, and pointer locks and confinement.
class Pointer {
public:
    bool start(Server& server);
    void stop();

    void motion(const process::display::PointerMotion& m);
    void relative(const process::display::PointerRelative& r);
    void button(const process::display::PointerButton& b);
    void axis(const process::display::PointerAxis& a);

    // For what drives the pointer: a pen over an app without tablet support, and fingers over one without touch.
    void move(double x, double y, uint32_t time_ms);
    void press(uint32_t button, bool pressed, uint32_t time_ms);

private:
    struct Watched {
        Pointer* owner = nullptr;
        wlr_pointer_constraint_v1* constraint = nullptr;
        Hook region, destroy;
        void on_region() { owner->on_region(constraint); }
        void on_destroy() { owner->on_constraint_gone(this); }
    };

    void on_new_constraint(wlr_pointer_constraint_v1* constraint);
    void on_focus_change(wlr_seat_pointer_focus_change_event* event);
    void on_region(wlr_pointer_constraint_v1* constraint);
    void on_constraint_gone(Watched* watched);
    void activate(wlr_pointer_constraint_v1* constraint);
    void release(wlr_pointer_constraint_v1* constraint);
    void follow_hint(wlr_pointer_constraint_v1* constraint);
    bool bring_inside();
    bool locked() const;
    bool confine(double& x, double& y) const;
    void place(double x, double y, uint32_t time_ms);
    void report();

    Server* server_ = nullptr;
    wlr_relative_pointer_manager_v1* relative_ = nullptr;
    wlr_pointer_constraints_v1* constraints_ = nullptr;
    wlr_pointer_constraint_v1* active_ = nullptr;
    std::list<std::unique_ptr<Watched>> watched_;
    double x_ = 0, y_ = 0;               // output pixels
    double origin_x_ = 0, origin_y_ = 0; // the focused surface's top left
    Hook new_constraint_, focus_change_;
};

} // namespace dv::compositor
