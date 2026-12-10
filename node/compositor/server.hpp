#pragma once
#include <cstdint>

#include "channel.hpp"
#include "wlr.hpp"

namespace dv::compositor {

// What every part of the compositor shares: the display, the scene, the one seat and the node's channel.
struct Server {
    wl_display* display = nullptr;
    wl_event_loop* loop = nullptr;
    wlr_renderer* renderer = nullptr;
    wlr_scene* scene = nullptr;
    wlr_seat* seat = nullptr;
    Channel channel;
    int width = 0, height = 0;

    // The surface at output point (x, y), with the point in the surface's coordinates; null over no surface.
    wlr_surface* surface_at(double x, double y, double& sx, double& sy) const;
    // Where an xdg surface's top left sits on the output.
    bool origin(wlr_surface* surface, double& x, double& y) const;
};

// Milliseconds on the monotonic clock, for events the compositor makes itself.
uint32_t now_ms();

} // namespace dv::compositor
