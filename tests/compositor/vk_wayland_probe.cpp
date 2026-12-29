// A Vulkan app under the compositor: presents frames of one colour, then exits 0. Args: frames, ms, RRGGBB.
#include <wayland-client.h>
#include <volk.h>
#include <vulkan/vulkan_wayland.h>

#include <chrono>
#include <cstring>
#include <thread>

#include "../process/vk_app.hpp"
#include "xdg-shell-protocol.h"

using namespace dv::process::test;

namespace {

constexpr uint32_t kCompositorVersion = 4;

struct Window {
    wl_display* display = nullptr;
    wl_compositor* compositor = nullptr;
    xdg_wm_base* wm = nullptr;
    wl_surface* surface = nullptr;
    VkExtent2D extent{};
    bool configured = false;
};

void on_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t) {
    auto* w = static_cast<Window*>(data);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
        w->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, kCompositorVersion));
    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
        w->wm = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
    }
}
void on_global_remove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kRegistry = {on_global, on_global_remove};

void on_ping(void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }
const xdg_wm_base_listener kWm = {on_ping};

void on_surface_configure(void* data, xdg_surface* xs, uint32_t serial) {
    xdg_surface_ack_configure(xs, serial);
    static_cast<Window*>(data)->configured = true;
}
const xdg_surface_listener kSurface = {on_surface_configure};

void on_toplevel_configure(void* data, xdg_toplevel*, int32_t width, int32_t height, wl_array*) {
    if (width > 0 && height > 0) static_cast<Window*>(data)->extent = {uint32_t(width), uint32_t(height)};
}
void on_toplevel_close(void*, xdg_toplevel*) { std::exit(0); }
const xdg_toplevel_listener kToplevel = {on_toplevel_configure, on_toplevel_close, nullptr, nullptr};

// Shows a toplevel and waits for the compositor's first configure, which gives its size.
void show(Window& w) {
    w.display = wl_display_connect(nullptr);
    if (!w.display) vk_fail("cannot connect to the compositor");
    wl_registry_add_listener(wl_display_get_registry(w.display), &kRegistry, &w);
    wl_display_roundtrip(w.display);
    if (!w.compositor || !w.wm) vk_fail("the compositor offers no wl_compositor or xdg_wm_base");
    xdg_wm_base_add_listener(w.wm, &kWm, &w);
    w.surface = wl_compositor_create_surface(w.compositor);
    xdg_surface* xs = xdg_wm_base_get_xdg_surface(w.wm, w.surface);
    xdg_surface_add_listener(xs, &kSurface, &w);
    xdg_toplevel_add_listener(xdg_surface_get_toplevel(xs), &kToplevel, &w);
    wl_surface_commit(w.surface);
    while (!w.configured) {
        if (wl_display_dispatch(w.display) < 0) vk_fail("the compositor closed the connection");
    }
    if (w.extent.width == 0) vk_fail("the compositor gave the toplevel no size");
}

SurfaceKind wayland_surface(const Window& w) {
    return {VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME, [&w](VkInstance instance) {
                VkWaylandSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR};
                info.display = w.display;
                info.surface = w.surface;
                VkSurfaceKHR surface = VK_NULL_HANDLE;
                const auto create = reinterpret_cast<PFN_vkCreateWaylandSurfaceKHR>(vkGetInstanceProcAddr(instance, "vkCreateWaylandSurfaceKHR"));
                vk_check(create(instance, &info, nullptr, &surface), "vkCreateWaylandSurfaceKHR");
                return surface;
            }};
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4) vk_fail("usage: vk_wayland_probe frames interval_ms RRGGBB");
    int frames = std::atoi(argv[1]);
    auto interval = std::chrono::milliseconds(std::atoi(argv[2]));
    Window w;
    show(w);
    VkApp app;
    app.open(wayland_surface(w), w.extent);
    std::printf("presenting %ux%u\n", w.extent.width, w.extent.height);
    std::fflush(stdout);
    VkClearColorValue colour = colour_of(argv[3]);
    for (int i = 0; i < frames; ++i) {
        app.present(colour);
        wl_display_dispatch_pending(w.display); // pings that arrived while Vulkan read the connection
        std::this_thread::sleep_for(interval);
    }
    app.close();
    wl_display_disconnect(w.display);
    return 0;
}
