// A Wayland app for the compositor tests: client MODE RRGGBB [CODE]; it shows one toplevel and prints what reaches it.
#include <dirent.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <wayland-client.h>

#include "xdg-shell-protocol.h"

namespace {

constexpr uint32_t kOpaque = 0xFF000000u;
constexpr uint32_t kColourMask = 0x00FFFFFFu;
constexpr int kBytesPerPixel = 4;
constexpr int kFallbackWidth = 640, kFallbackHeight = 480;
constexpr int kSeatVersion = 1;
constexpr int kCompositorVersion = 4;

struct App {
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wm = nullptr;
    wl_seat* seat = nullptr;
    wl_surface* surface = nullptr;
    std::string mode;
    uint32_t colour = 0;
    int code = 0;
    int width = kFallbackWidth, height = kFallbackHeight;
    bool configured = false;
};

void say(const char* text) {
    std::fputs(text, stdout);
    std::fflush(stdout);
}

void on_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t) {
    App* a = static_cast<App*>(data);
    if (!std::strcmp(iface, wl_compositor_interface.name))
        a->compositor = static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, kCompositorVersion));
    else if (!std::strcmp(iface, wl_shm_interface.name))
        a->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    else if (!std::strcmp(iface, xdg_wm_base_interface.name))
        a->wm = static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, 1));
    else if (!std::strcmp(iface, wl_seat_interface.name))
        a->seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, kSeatVersion));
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
const xdg_toplevel_listener kToplevel = {on_toplevel_configure, on_toplevel_close, nullptr, nullptr};

wl_buffer* fill(App& a, uint32_t colour) {
    int stride = a.width * kBytesPerPixel;
    int size = stride * a.height;
    int fd = memfd_create("dv-client", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) return nullptr;
    auto* px = static_cast<uint32_t*>(mmap(nullptr, size_t(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    for (int i = 0; i < a.width * a.height; ++i) px[i] = kOpaque | colour;
    munmap(px, size_t(size));
    wl_shm_pool* pool = wl_shm_create_pool(a.shm, fd, size);
    wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, a.width, a.height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return b;
}

void draw(App& a, uint32_t colour);

// "animate" draws a new frame for every frame the compositor shows.
void on_frame_done(void* data, wl_callback* cb, uint32_t) {
    wl_callback_destroy(cb);
    App* a = static_cast<App*>(data);
    a->colour = (a->colour + 1) & kColourMask;
    draw(*a, a->colour);
}
const wl_callback_listener kFrame = {on_frame_done};

void draw(App& a, uint32_t colour) {
    if (a.mode == "animate") wl_callback_add_listener(wl_surface_frame(a.surface), &kFrame, &a);
    wl_surface_attach(a.surface, fill(a, colour), 0, 0);
    wl_surface_damage_buffer(a.surface, 0, 0, a.width, a.height);
    wl_surface_commit(a.surface);
}

void on_surface_configure(void* data, xdg_surface* xs, uint32_t serial) {
    App* a = static_cast<App*>(data);
    xdg_surface_ack_configure(xs, serial);
    if (a->configured) return;
    a->configured = true;
    draw(*a, a->colour);
    std::printf("mapped %dx%d\n", a->width, a->height);
    std::fflush(stdout);
    if (a->mode == "exit") std::exit(a->code);
    if (a->mode == "signal") raise(SIGUSR1);
}
const xdg_surface_listener kSurface = {on_surface_configure};

void on_keymap(void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t) { close(fd); }
void on_enter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {}
void on_leave(void*, wl_keyboard*, uint32_t, wl_surface*) {}
void on_key(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
    std::printf("key %u %u\n", key, state);
    std::fflush(stdout);
}
void on_modifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
const wl_keyboard_listener kKeyboard = {on_keymap, on_enter, on_leave, on_key, on_modifiers, nullptr};

void on_pointer_enter(void*, wl_pointer*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) {}
void on_pointer_leave(void*, wl_pointer*, uint32_t, wl_surface*) {}
void on_pointer_motion(void*, wl_pointer*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void on_pointer_button(void*, wl_pointer*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
    std::printf("button %u %u\n", button, state);
    std::fflush(stdout);
}
void on_pointer_axis(void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) {}
const wl_pointer_listener kPointer = {on_pointer_enter, on_pointer_leave, on_pointer_motion, on_pointer_button, on_pointer_axis,
                                      nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

void print_fds() {
    DIR* d = opendir("/proc/self/fd");
    int own = dirfd(d);
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] != '.' && std::atoi(e->d_name) != own) std::printf("fd %s\n", e->d_name);
    }
    closedir(d);
    std::fflush(stdout);
}

void print_blocked_signals() {
    FILE* f = std::fopen("/proc/self/status", "r");
    char line[256];
    while (f && std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "SigBlk:", 7) == 0) std::fputs(line, stdout);
    }
    if (f) std::fclose(f);
    std::fflush(stdout);
}

void on_term(int) {
    const char text[] = "term\n";
    [[maybe_unused]] ssize_t n = write(STDOUT_FILENO, text, sizeof(text) - 1);
    _exit(0);
}

int show(App& a) {
    wl_display* d = wl_display_connect(nullptr);
    if (!d) return 1;
    wl_registry_add_listener(wl_display_get_registry(d), &kRegistry, &a);
    wl_display_roundtrip(d);
    if (!a.compositor || !a.shm || !a.wm || !a.seat) return 1;
    xdg_wm_base_add_listener(a.wm, &kWm, &a);
    wl_keyboard_add_listener(wl_seat_get_keyboard(a.seat), &kKeyboard, &a);
    wl_pointer_add_listener(wl_seat_get_pointer(a.seat), &kPointer, &a);
    a.surface = wl_compositor_create_surface(a.compositor);
    xdg_surface* xs = xdg_wm_base_get_xdg_surface(a.wm, a.surface);
    xdg_surface_add_listener(xs, &kSurface, &a);
    xdg_toplevel_add_listener(xdg_surface_get_toplevel(xs), &kToplevel, &a);
    wl_surface_commit(a.surface);
    while (wl_display_dispatch(d) != -1) {}
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    App a;
    a.mode = argc > 1 ? argv[1] : "show";
    a.colour = argc > 2 ? uint32_t(std::strtoul(argv[2], nullptr, 16)) : 0;
    a.code = argc > 3 ? std::atoi(argv[3]) : 0;
    if (a.mode == "fds") print_fds();
    if (a.mode == "term") {
        print_blocked_signals();
        signal(SIGTERM, on_term);
    }
    if (a.mode == "launcher") {
        if (fork() == 0) {
            execl(argv[0], argv[0], "show", argc > 2 ? argv[2] : "0", nullptr);
            _exit(1);
        }
        say("launched\n");
        return 0;
    }
    return show(a);
}
