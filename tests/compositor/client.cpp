// A Wayland app for the compositor tests: one toplevel filled with the colour given (RRGGBB), keys printed as they arrive.
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <wayland-client.h>

#include "xdg-shell-protocol.h"

namespace {

constexpr uint32_t kOpaque = 0xFF000000u;
constexpr int kBytesPerPixel = 4;
constexpr int kFallbackWidth = 640, kFallbackHeight = 480;

struct App {
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wm = nullptr;
    wl_seat* seat = nullptr;
    wl_surface* surface = nullptr;
    xdg_surface* xsurface = nullptr;
    uint32_t colour = 0;
    int width = kFallbackWidth, height = kFallbackHeight;
    bool configured = false;
};

void on_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t) {
    App* a = static_cast<App*>(data);
    if (!std::strcmp(iface, wl_compositor_interface.name))
        a->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, 4));
    else if (!std::strcmp(iface, wl_shm_interface.name))
        a->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    else if (!std::strcmp(iface, xdg_wm_base_interface.name))
        a->wm = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
    else if (!std::strcmp(iface, wl_seat_interface.name))
        a->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, 1));
}
void on_global_remove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kRegistry = {on_global, on_global_remove};

void on_ping(void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }
const xdg_wm_base_listener kWm = {on_ping};

void on_toplevel_configure(void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array*) {
    App* a = static_cast<App*>(data);
    if (w > 0 && h > 0) {
        a->width = w;
        a->height = h;
    }
}
void on_toplevel_close(void*, xdg_toplevel*) { std::exit(0); }
void on_toplevel_bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
void on_toplevel_caps(void*, xdg_toplevel*, wl_array*) {}
const xdg_toplevel_listener kToplevel = {on_toplevel_configure, on_toplevel_close, on_toplevel_bounds, on_toplevel_caps};

wl_buffer* fill(App& a) {
    int stride = a.width * kBytesPerPixel;
    int size = stride * a.height;
    int fd = memfd_create("dv-client", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) return nullptr;
    auto* px = static_cast<uint32_t*>(mmap(nullptr, size_t(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    for (int i = 0; i < a.width * a.height; ++i) px[i] = kOpaque | a.colour;
    munmap(px, size_t(size));
    wl_shm_pool* pool = wl_shm_create_pool(a.shm, fd, size);
    wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, a.width, a.height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return b;
}

void on_surface_configure(void* data, xdg_surface* xs, uint32_t serial) {
    App* a = static_cast<App*>(data);
    xdg_surface_ack_configure(xs, serial);
    if (a->configured) return;
    a->configured = true;
    wl_surface_attach(a->surface, fill(*a), 0, 0);
    wl_surface_damage_buffer(a->surface, 0, 0, a->width, a->height);
    wl_surface_commit(a->surface);
    std::printf("mapped %dx%d\n", a->width, a->height);
    std::fflush(stdout);
}
const xdg_surface_listener kSurface = {on_surface_configure};

void on_keymap(void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t) { close(fd); }
void on_enter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {
    std::printf("focus\n");
    std::fflush(stdout);
}
void on_leave(void*, wl_keyboard*, uint32_t, wl_surface*) {}
void on_key(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
    std::printf("key %u %u\n", key, state);
    std::fflush(stdout);
}
void on_modifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
const wl_keyboard_listener kKeyboard = {on_keymap, on_enter, on_leave, on_key, on_modifiers, nullptr};

} // namespace

int main(int argc, char** argv) {
    App a;
    a.colour = argc > 1 ? uint32_t(std::strtoul(argv[1], nullptr, 16)) : 0;
    wl_display* d = wl_display_connect(nullptr);
    if (!d) return 1;
    wl_registry_add_listener(wl_display_get_registry(d), &kRegistry, &a);
    wl_display_roundtrip(d);
    if (!a.compositor || !a.shm || !a.wm || !a.seat) return 1;
    xdg_wm_base_add_listener(a.wm, &kWm, &a);
    wl_keyboard_add_listener(wl_seat_get_keyboard(a.seat), &kKeyboard, &a);
    a.surface = wl_compositor_create_surface(a.compositor);
    a.xsurface = xdg_wm_base_get_xdg_surface(a.wm, a.surface);
    xdg_surface_add_listener(a.xsurface, &kSurface, &a);
    xdg_toplevel_add_listener(xdg_surface_get_toplevel(a.xsurface), &kToplevel, &a);
    wl_surface_commit(a.surface);
    while (wl_display_dispatch(d) != -1) {}
    return 0;
}
