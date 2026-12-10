#pragma once
#include <sys/types.h>

#include <list>
#include <memory>
#include <string>

#include "hook.hpp"
#include "keyboard.hpp"
#include "server.hpp"

namespace dv::compositor {

// X11 apps through Xwayland, started when the first connects; only clients holding the tree's cookie get in.
class Xwayland {
public:
    bool start(Server& server, wlr_compositor* compositor, Keyboard& keyboard);
    void stop();
    const char* display_name() const { return xwayland_ ? xwayland_->display_name : nullptr; }
    const std::string& authority() const { return authority_; }
    pid_t pid() const;
    void resize();

private:
    // An X window: managed ones fill the output like toplevels; override-redirect ones (menus) sit where they ask.
    struct Window {
        Xwayland* owner = nullptr;
        wlr_xwayland_surface* xsurface = nullptr;
        wlr_scene_tree* tree = nullptr;
        Hook associate, dissociate, destroy, map_request, request_configure, set_geometry, map, unmap;
        void on_associate();
        void on_dissociate();
        void on_map_request();
        void on_request_configure(wlr_xwayland_surface_configure_event* event);
        void on_set_geometry();
        void on_map();
        void on_unmap();
        void on_destroy() { owner->forget(this); }
        void fill_output();
    };

    bool write_authority();
    void on_new_surface(wlr_xwayland_surface* xsurface);
    void forget(Window* window);

    Server* server_ = nullptr;
    Keyboard* keyboard_ = nullptr;
    wlr_xwayland_shell_v1* shell_ = nullptr;
    wlr_xwayland_server* xserver_ = nullptr;
    wlr_xwayland* xwayland_ = nullptr;
    std::string authority_; // the Xauthority file in the tree's own runtime directory
    std::list<std::unique_ptr<Window>> windows_;
    Hook new_surface_;
};

} // namespace dv::compositor
