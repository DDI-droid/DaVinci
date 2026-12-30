// A Wayland app for the compositor tests: client MODE RRGGBB [CODE]; it shows one toplevel and prints what reaches it.
#include <dirent.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "cursor-shape-v1-protocol.h"
#include "pointer-constraints-unstable-v1-protocol.h"
#include "relative-pointer-unstable-v1-protocol.h"
#include "tablet-v2-protocol.h"
#include "text-input-unstable-v3-protocol.h"
#include "xdg-shell-protocol.h"

namespace {

constexpr uint32_t kOpaque = 0xFF000000u;
constexpr uint32_t kColourMask = 0x00FFFFFFu;
constexpr int kBytesPerPixel = 4;
constexpr int kFallbackWidth = 640, kFallbackHeight = 480;
constexpr uint32_t kSeatVersion = 8;
constexpr uint32_t kCompositorVersion = 4;
constexpr uint32_t kXkbEvdevOffset = 8;
constexpr size_t kUtf8Max = 16;
constexpr useconds_t kSaveUs = 300000, kBusyUs = 900000;
constexpr uint32_t kAnswerColour = 0xCC8844;
// What the modes ask for, and what the tests look for.
constexpr int kRegionX = 10, kRegionY = 10, kRegionSide = 40;
constexpr double kHintX = 11, kHintY = 22;
constexpr int kRelativesBeforeUnlock = 2;
constexpr int kCaretX = 5, kCaretY = 6, kCaretWidth = 7, kCaretHeight = 8;
constexpr int kCursorSide = 16, kHotspotX = 3, kHotspotY = 4;

struct App {
    wl_display* display = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wm = nullptr;
    wl_seat* seat = nullptr;
    zwp_relative_pointer_manager_v1* relative = nullptr;
    zwp_pointer_constraints_v1* constraints = nullptr;
    zwp_tablet_manager_v2* tablets = nullptr;
    zwp_text_input_manager_v3* text_inputs = nullptr;
    wp_cursor_shape_manager_v1* shapes = nullptr;
    wl_surface* surface = nullptr;
    wl_pointer* pointer = nullptr;
    std::string mode;
    uint32_t colour = 0;
    int code = 0;
    int width = kFallbackWidth, height = kFallbackHeight;
    int drawn_width = 0, drawn_height = 0;
    bool configured = false;
    bool entered = false;
    uint32_t enter_serial = 0;
    zwp_locked_pointer_v1* lock = nullptr;
    bool locked = false;
    int relatives = 0; // raw motions while locked
    zwp_text_input_v3* text = nullptr;
    bool text_done = false;
    xkb_context* xkb = nullptr;
    xkb_state* keys = nullptr;
    std::map<zwp_tablet_tool_v2*, uint32_t> tool_types;
};

[[gnu::format(printf, 1, 2)]] void say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fflush(stdout);
}

template <class T>
T* bind_global(wl_registry* reg, uint32_t name, const wl_interface* iface, uint32_t version) {
    return static_cast<T*>(wl_registry_bind(reg, name, iface, version));
}

void on_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t) {
    App* a = static_cast<App*>(data);
    auto is = [&](const wl_interface& i) { return std::strcmp(iface, i.name) == 0; };
    if (is(wl_compositor_interface)) a->compositor = bind_global<wl_compositor>(reg, name, &wl_compositor_interface, kCompositorVersion);
    else if (is(wl_shm_interface)) a->shm = bind_global<wl_shm>(reg, name, &wl_shm_interface, 1);
    else if (is(xdg_wm_base_interface)) a->wm = bind_global<xdg_wm_base>(reg, name, &xdg_wm_base_interface, 1);
    else if (is(wl_seat_interface)) a->seat = bind_global<wl_seat>(reg, name, &wl_seat_interface, kSeatVersion);
    else if (is(zwp_relative_pointer_manager_v1_interface))
        a->relative = bind_global<zwp_relative_pointer_manager_v1>(reg, name, &zwp_relative_pointer_manager_v1_interface, 1);
    else if (is(zwp_pointer_constraints_v1_interface))
        a->constraints = bind_global<zwp_pointer_constraints_v1>(reg, name, &zwp_pointer_constraints_v1_interface, 1);
    else if (is(zwp_tablet_manager_v2_interface))
        a->tablets = bind_global<zwp_tablet_manager_v2>(reg, name, &zwp_tablet_manager_v2_interface, 1);
    else if (is(zwp_text_input_manager_v3_interface))
        a->text_inputs = bind_global<zwp_text_input_manager_v3>(reg, name, &zwp_text_input_manager_v3_interface, 1);
    else if (is(wp_cursor_shape_manager_v1_interface))
        a->shapes = bind_global<wp_cursor_shape_manager_v1>(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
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

wl_buffer* fill(App& a, int width, int height, uint32_t colour) {
    int stride = width * kBytesPerPixel;
    int size = stride * height;
    int fd = memfd_create("dv-client", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size) != 0) return nullptr;
    auto* px = static_cast<uint32_t*>(mmap(nullptr, size_t(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    for (int i = 0; i < width * height; ++i) px[i] = kOpaque | colour;
    munmap(px, size_t(size));
    wl_shm_pool* pool = wl_shm_create_pool(a.shm, fd, size);
    wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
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
    wl_surface_attach(a.surface, fill(a, a.width, a.height, colour), 0, 0);
    wl_surface_damage_buffer(a.surface, 0, 0, a.width, a.height);
    wl_surface_commit(a.surface);
    a.drawn_width = a.width;
    a.drawn_height = a.height;
}

timespec now() {
    timespec at{};
    clock_gettime(CLOCK_MONOTONIC, &at);
    return at;
}

// "answer" says when a finger or a movement came, by the clock that all programs of the machine share, and shows another colour.
void answer(App& a, const timespec& came) {
    if (a.mode != "answer") return;
    a.colour ^= kAnswerColour;
    draw(a, a.colour);
    say("answered %lld\n", static_cast<long long>(came.tv_sec) * 1000000000 + came.tv_nsec);
}

void on_surface_configure(void* data, xdg_surface* xs, uint32_t serial) {
    App* a = static_cast<App*>(data);
    xdg_surface_ack_configure(xs, serial);
    if (a->configured) {
        if (a->width == a->drawn_width && a->height == a->drawn_height) return;
        draw(*a, a->colour);
        say("resized %dx%d\n", a->width, a->height);
        return;
    }
    a->configured = true;
    draw(*a, a->colour);
    say("mapped %dx%d\n", a->width, a->height);
    if (a->mode == "busy") {
        wl_display_flush(a->display);
        usleep(kBusyUs);
    }
    if (a->mode == "exit") std::exit(a->code);
    if (a->mode == "signal") raise(SIGUSR1);
}
const xdg_surface_listener kSurface = {on_surface_configure};

// Keyboard: each pressed key also prints the text the current keymap gives it.
void on_keymap(void* data, wl_keyboard*, uint32_t, int32_t fd, uint32_t size) {
    App* a = static_cast<App*>(data);
    void* text = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (text == MAP_FAILED) return;
    xkb_keymap* map = xkb_keymap_new_from_string(a->xkb, static_cast<const char*>(text), XKB_KEYMAP_FORMAT_TEXT_V1,
                                                 XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(text, size);
    if (!map) return;
    if (a->keys) xkb_state_unref(a->keys);
    a->keys = xkb_state_new(map);
    xkb_keymap_unref(map);
    say("keymap\n");
}
void on_keyboard_enter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) { say("keyboard-enter\n"); }
void on_keyboard_leave(void*, wl_keyboard*, uint32_t, wl_surface*) {}
void on_key(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
    App* a = static_cast<App*>(data);
    say("key %u %u\n", key, state);
    char text[kUtf8Max] = {};
    if (state && a->keys && xkb_state_key_get_utf8(a->keys, key + kXkbEvdevOffset, text, sizeof(text)) > 0) say("keysym %s\n", text);
}
void on_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    App* a = static_cast<App*>(data);
    if (a->keys) xkb_state_update_mask(a->keys, depressed, latched, locked, 0, 0, group);
}
void on_repeat_info(void*, wl_keyboard*, int32_t, int32_t) {}
const wl_keyboard_listener kKeyboard = {on_keymap, on_keyboard_enter, on_keyboard_leave, on_key, on_modifiers, on_repeat_info};

// Locked pointer: after a few raw motions the app unlocks, hinting where the cursor should be.
void on_locked(void* data, zwp_locked_pointer_v1*) {
    static_cast<App*>(data)->locked = true;
    say("locked\n");
}
void on_unlocked(void*, zwp_locked_pointer_v1*) { say("unlocked\n"); }
const zwp_locked_pointer_v1_listener kLocked = {on_locked, on_unlocked};
void on_confined(void*, zwp_confined_pointer_v1*) { say("confined\n"); }
void on_unconfined(void*, zwp_confined_pointer_v1*) { say("unconfined\n"); }
const zwp_confined_pointer_v1_listener kConfined = {on_confined, on_unconfined};

void on_relative(void* data, zwp_relative_pointer_v1*, uint32_t, uint32_t, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t raw_dx,
                 wl_fixed_t raw_dy) {
    App* a = static_cast<App*>(data);
    say("relative %.1f %.1f %.1f %.1f\n", wl_fixed_to_double(dx), wl_fixed_to_double(dy), wl_fixed_to_double(raw_dx),
        wl_fixed_to_double(raw_dy));
    if (!a->lock || !a->locked || ++a->relatives < kRelativesBeforeUnlock) return;
    zwp_locked_pointer_v1_set_cursor_position_hint(a->lock, wl_fixed_from_double(kHintX), wl_fixed_from_double(kHintY));
    wl_surface_commit(a->surface);
    zwp_locked_pointer_v1_destroy(a->lock);
    a->lock = nullptr;
    say("unlock-requested\n");
}
const zwp_relative_pointer_v1_listener kRelative = {on_relative};

void set_image_cursor(App& a, uint32_t serial) {
    wl_surface* cursor = wl_compositor_create_surface(a.compositor);
    wl_surface_attach(cursor, fill(a, kCursorSide, kCursorSide, a.colour), 0, 0);
    wl_surface_damage_buffer(cursor, 0, 0, kCursorSide, kCursorSide);
    wl_surface_commit(cursor);
    wl_pointer_set_cursor(a.pointer, serial, cursor, kHotspotX, kHotspotY);
}

// What each mode does once the pointer first enters.
void on_first_enter(App& a, uint32_t serial) {
    auto lifetime = ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT;
    if (a.mode == "lock" && a.constraints) {
        a.lock = zwp_pointer_constraints_v1_lock_pointer(a.constraints, a.surface, a.pointer, nullptr, lifetime);
        zwp_locked_pointer_v1_add_listener(a.lock, &kLocked, &a);
    } else if (a.mode == "confine" && a.constraints) {
        wl_region* region = wl_compositor_create_region(a.compositor);
        wl_region_add(region, kRegionX, kRegionY, kRegionSide, kRegionSide);
        zwp_confined_pointer_v1* confined = zwp_pointer_constraints_v1_confine_pointer(a.constraints, a.surface, a.pointer, region, lifetime);
        zwp_confined_pointer_v1_add_listener(confined, &kConfined, &a);
        wl_region_destroy(region);
    } else if (a.mode == "cursor-shape" && a.shapes) {
        wp_cursor_shape_device_v1* device = wp_cursor_shape_manager_v1_get_pointer(a.shapes, a.pointer);
        wp_cursor_shape_device_v1_set_shape(device, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT);
    } else if (a.mode == "cursor-image") {
        set_image_cursor(a, serial);
    }
}

void on_pointer_enter(void* data, wl_pointer*, uint32_t serial, wl_surface*, wl_fixed_t x, wl_fixed_t y) {
    App* a = static_cast<App*>(data);
    say("pointer-enter %.1f %.1f\n", wl_fixed_to_double(x), wl_fixed_to_double(y));
    a->enter_serial = serial;
    if (!a->entered) on_first_enter(*a, serial);
    a->entered = true;
}
void on_pointer_leave(void*, wl_pointer*, uint32_t, wl_surface*) {}
void on_pointer_motion(void* data, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    const timespec came = now();
    say("motion %.1f %.1f\n", wl_fixed_to_double(x), wl_fixed_to_double(y));
    answer(*static_cast<App*>(data), came);
}
void on_pointer_button(void* data, wl_pointer*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
    App* a = static_cast<App*>(data);
    say("button %u %u\n", button, state);
    if (a->mode == "cursor-image" && state) wl_pointer_set_cursor(a->pointer, a->enter_serial, nullptr, 0, 0);
}
void on_pointer_axis(void*, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
    say("axis %u %.1f\n", axis, wl_fixed_to_double(value));
}
void on_pointer_frame(void*, wl_pointer*) {}
void on_axis_source(void*, wl_pointer*, uint32_t source) { say("axis-source %u\n", source); }
void on_axis_stop(void*, wl_pointer*, uint32_t, uint32_t axis) { say("axis-stop %u\n", axis); }
void on_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}
void on_axis_value120(void*, wl_pointer*, uint32_t axis, int32_t value) { say("axis120 %u %d\n", axis, value); }
void on_axis_direction(void*, wl_pointer*, uint32_t, uint32_t) {}
const wl_pointer_listener kPointer = {on_pointer_enter, on_pointer_leave, on_pointer_motion, on_pointer_button,
                                      on_pointer_axis,  on_pointer_frame, on_axis_source,    on_axis_stop,
                                      on_axis_discrete, on_axis_value120, on_axis_direction};

void on_touch_down(void* data, wl_touch*, uint32_t, uint32_t, wl_surface*, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    const timespec came = now();
    say("touch-down %d %.1f %.1f\n", id, wl_fixed_to_double(x), wl_fixed_to_double(y));
    answer(*static_cast<App*>(data), came);
}
void on_touch_up(void*, wl_touch*, uint32_t, uint32_t, int32_t id) { say("touch-up %d\n", id); }
void on_touch_motion(void*, wl_touch*, uint32_t, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    say("touch-motion %d %.1f %.1f\n", id, wl_fixed_to_double(x), wl_fixed_to_double(y));
}
void on_touch_frame(void*, wl_touch*) { say("touch-frame\n"); }
void on_touch_cancel(void*, wl_touch*) { say("touch-cancel\n"); }
void on_touch_shape(void*, wl_touch*, int32_t, wl_fixed_t, wl_fixed_t) {}
void on_touch_orientation(void*, wl_touch*, int32_t, wl_fixed_t) {}
const wl_touch_listener kTouch = {on_touch_down,  on_touch_up,    on_touch_motion,     on_touch_frame,
                                  on_touch_cancel, on_touch_shape, on_touch_orientation};

// Tablet: the tools the compositor announces, and what each reports.
const char* tool_name(uint32_t type) { return type == ZWP_TABLET_TOOL_V2_TYPE_ERASER ? "eraser" : "pen"; }
void on_tool_type(void* data, zwp_tablet_tool_v2* tool, uint32_t type) { static_cast<App*>(data)->tool_types[tool] = type; }
void on_tool_serial(void*, zwp_tablet_tool_v2*, uint32_t, uint32_t) {}
void on_tool_wacom(void*, zwp_tablet_tool_v2*, uint32_t, uint32_t) {}
void on_tool_capability(void*, zwp_tablet_tool_v2*, uint32_t) {}
void on_tool_done(void* data, zwp_tablet_tool_v2* tool) { say("tool %s\n", tool_name(static_cast<App*>(data)->tool_types[tool])); }
void on_tool_removed(void*, zwp_tablet_tool_v2*) {}
void on_proximity_in(void* data, zwp_tablet_tool_v2* tool, uint32_t, zwp_tablet_v2*, wl_surface*) {
    say("pen-in %s\n", tool_name(static_cast<App*>(data)->tool_types[tool]));
}
void on_proximity_out(void*, zwp_tablet_tool_v2*) { say("pen-out\n"); }
void on_tool_down(void*, zwp_tablet_tool_v2*, uint32_t) { say("pen-down\n"); }
void on_tool_up(void*, zwp_tablet_tool_v2*) { say("pen-up\n"); }
void on_tool_motion(void*, zwp_tablet_tool_v2*, wl_fixed_t x, wl_fixed_t y) {
    say("pen-motion %.1f %.1f\n", wl_fixed_to_double(x), wl_fixed_to_double(y));
}
void on_tool_pressure(void*, zwp_tablet_tool_v2*, uint32_t pressure) { say("pen-pressure %u\n", pressure); }
void on_tool_distance(void*, zwp_tablet_tool_v2*, uint32_t distance) { say("pen-distance %u\n", distance); }
void on_tool_tilt(void*, zwp_tablet_tool_v2*, wl_fixed_t x, wl_fixed_t y) {
    say("pen-tilt %.1f %.1f\n", wl_fixed_to_double(x), wl_fixed_to_double(y));
}
void on_tool_rotation(void*, zwp_tablet_tool_v2*, wl_fixed_t degrees) { say("pen-rotation %.1f\n", wl_fixed_to_double(degrees)); }
void on_tool_slider(void*, zwp_tablet_tool_v2*, int32_t) {}
void on_tool_wheel(void*, zwp_tablet_tool_v2*, wl_fixed_t, int32_t) {}
void on_tool_button(void*, zwp_tablet_tool_v2*, uint32_t, uint32_t button, uint32_t state) { say("pen-button %u %u\n", button, state); }
void on_tool_frame(void*, zwp_tablet_tool_v2*, uint32_t) {}
const zwp_tablet_tool_v2_listener kTool = {on_tool_type,     on_tool_serial,   on_tool_wacom,    on_tool_capability, on_tool_done,
                                           on_tool_removed,  on_proximity_in,  on_proximity_out, on_tool_down,       on_tool_up,
                                           on_tool_motion,   on_tool_pressure, on_tool_distance, on_tool_tilt,       on_tool_rotation,
                                           on_tool_slider,   on_tool_wheel,    on_tool_button,   on_tool_frame};

void on_tablet_added(void*, zwp_tablet_seat_v2*, zwp_tablet_v2*) {}
void on_tool_added(void* data, zwp_tablet_seat_v2*, zwp_tablet_tool_v2* tool) { zwp_tablet_tool_v2_add_listener(tool, &kTool, data); }
void on_pad_added(void*, zwp_tablet_seat_v2*, zwp_tablet_pad_v2*) {}
const zwp_tablet_seat_v2_listener kTabletSeat = {on_tablet_added, on_tool_added, on_pad_added};

void on_text_enabled(void*, wl_callback* cb, uint32_t) {
    wl_callback_destroy(cb);
    say("text-enabled\n");
}
const wl_callback_listener kTextEnabled = {on_text_enabled};

// Text input: enabled on enter with a caret, and disabled after the first edit arrives.
void on_text_enter(void* data, zwp_text_input_v3* text, wl_surface*) {
    say("text-enter\n");
    App* a = static_cast<App*>(data);
    if (a->text_done) return;
    zwp_text_input_v3_enable(text);
    zwp_text_input_v3_set_content_type(text, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL);
    zwp_text_input_v3_set_cursor_rectangle(text, kCaretX, kCaretY, kCaretWidth, kCaretHeight);
    zwp_text_input_v3_commit(text);
    wl_callback_add_listener(wl_display_sync(a->display), &kTextEnabled, a);
}
void on_text_leave(void*, zwp_text_input_v3*, wl_surface*) { say("text-leave\n"); }
void on_preedit(void*, zwp_text_input_v3*, const char* text, int32_t begin, int32_t end) {
    say("preedit %s %d %d\n", text ? text : "", begin, end);
}
void on_commit_string(void*, zwp_text_input_v3*, const char* text) { say("commit %s\n", text ? text : ""); }
void on_delete_surrounding(void*, zwp_text_input_v3*, uint32_t before, uint32_t after) { say("delete %u %u\n", before, after); }
void on_text_done(void* data, zwp_text_input_v3* text, uint32_t) {
    App* a = static_cast<App*>(data);
    say("text-done\n");
    if (a->text_done) return;
    a->text_done = true;
    zwp_text_input_v3_disable(text);
    zwp_text_input_v3_commit(text);
    say("text-disabled\n");
}
const zwp_text_input_v3_listener kText = {on_text_enter, on_text_leave, on_preedit, on_commit_string, on_delete_surrounding, on_text_done};

// Each mode binds only the protocols it tests, so the others see an app without them.
void attach_input(App& a) {
    a.pointer = wl_seat_get_pointer(a.seat);
    wl_pointer_add_listener(a.pointer, &kPointer, &a);
    wl_keyboard_add_listener(wl_seat_get_keyboard(a.seat), &kKeyboard, &a);
    if (a.mode != "mouse") wl_touch_add_listener(wl_seat_get_touch(a.seat), &kTouch, &a);
    bool constrained = a.mode == "lock" || a.mode == "confine";
    if (constrained && a.relative) {
        zwp_relative_pointer_v1_add_listener(zwp_relative_pointer_manager_v1_get_relative_pointer(a.relative, a.pointer), &kRelative, &a);
    }
    if (a.mode == "pen" && a.tablets) zwp_tablet_seat_v2_add_listener(zwp_tablet_manager_v2_get_tablet_seat(a.tablets, a.seat), &kTabletSeat, &a);
    if (a.mode == "text" && a.text_inputs) {
        a.text = zwp_text_input_manager_v3_get_text_input(a.text_inputs, a.seat);
        zwp_text_input_v3_add_listener(a.text, &kText, &a);
    }
}

void print_fds() {
    DIR* d = opendir("/proc/self/fd");
    int own = dirfd(d);
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] != '.' && std::atoi(e->d_name) != own) say("fd %s\n", e->d_name);
    }
    closedir(d);
}

void print_blocked_signals() {
    FILE* f = std::fopen("/proc/self/status", "r");
    char line[256];
    while (f && std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "SigBlk:", 7) == 0) say("%s", line);
    }
    if (f) std::fclose(f);
}

void on_term(int) {
    const char text[] = "term\n";
    [[maybe_unused]] ssize_t n = write(STDOUT_FILENO, text, sizeof(text) - 1);
    _exit(0);
}

// "save" takes its time after SIGTERM, then says whether its display still answers.
int save(wl_display* display, const sigset_t& term) {
    int got = 0;
    sigwait(&term, &got);
    usleep(kSaveUs);
    say(wl_display_roundtrip(display) != -1 ? "saved\n" : "lost its display\n");
    return 0;
}

int show(App& a) {
    sigset_t term;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    if (a.mode == "save") sigprocmask(SIG_BLOCK, &term, nullptr);
    wl_display* d = wl_display_connect(nullptr);
    if (!d) return 1;
    a.display = d;
    a.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    wl_registry_add_listener(wl_display_get_registry(d), &kRegistry, &a);
    wl_display_roundtrip(d);
    if (!a.compositor || !a.shm || !a.wm || !a.seat) return 1;
    xdg_wm_base_add_listener(a.wm, &kWm, &a);
    a.surface = wl_compositor_create_surface(a.compositor);
    attach_input(a);
    xdg_surface* xs = xdg_wm_base_get_xdg_surface(a.wm, a.surface);
    xdg_surface_add_listener(xs, &kSurface, &a);
    xdg_toplevel_add_listener(xdg_surface_get_toplevel(xs), &kToplevel, &a);
    wl_surface_commit(a.surface);
    while (wl_display_dispatch(d) != -1) {
        if (a.mode == "save" && a.configured) return save(d, term);
    }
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
