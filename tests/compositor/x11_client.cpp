// An X11 app for the compositor tests: x11_client MODE RRGGBB; one window of that colour, printing what reaches it.
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <xcb/xcb.h>

namespace {

constexpr uint16_t kInitialSide = 100;
constexpr uint8_t kEventTypeMask = 0x7F;
constexpr xcb_keycode_t kEvdevOffset = 8;
constexpr const char* kNoAuthority = "/nonexistent-xauthority";

[[gnu::format(printf, 1, 2)]] void say(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::fflush(stdout);
}

xcb_connection_t* open_connection() {
    xcb_connection_t* c = xcb_connect(nullptr, nullptr);
    if (!xcb_connection_has_error(c)) return c;
    xcb_disconnect(c);
    return nullptr;
}

void open_window(xcb_connection_t* c, uint32_t colour) {
    xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_window_t window = xcb_generate_id(c);
    uint32_t events = XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_KEY_PRESS |
                      XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE;
    uint32_t values[] = {colour, events};
    xcb_create_window(c, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, kInitialSide, kInitialSide, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    xcb_map_window(c, window);
    xcb_flush(c);
}

// Prints each event and repaints what is exposed; "brief" ends once the window has been made fullscreen.
int run(xcb_connection_t* c, bool brief) {
    bool done = false;
    while (!done) {
        xcb_generic_event_t* e = xcb_wait_for_event(c);
        if (!e) break;
        switch (e->response_type & kEventTypeMask) {
        case XCB_EXPOSE: {
            auto* ev = reinterpret_cast<xcb_expose_event_t*>(e);
            xcb_clear_area(c, 0, ev->window, 0, 0, 0, 0);
            xcb_flush(c);
            break;
        }
        case XCB_CONFIGURE_NOTIFY: {
            auto* ev = reinterpret_cast<xcb_configure_notify_event_t*>(e);
            say("configured %ux%u\n", ev->width, ev->height);
            done = brief && ev->width > kInitialSide;
            break;
        }
        case XCB_KEY_PRESS:
        case XCB_KEY_RELEASE: {
            auto* ev = reinterpret_cast<xcb_key_press_event_t*>(e);
            say("key %u %u\n", unsigned(ev->detail - kEvdevOffset), (e->response_type & kEventTypeMask) == XCB_KEY_PRESS ? 1u : 0u);
            break;
        }
        case XCB_BUTTON_PRESS:
        case XCB_BUTTON_RELEASE: {
            auto* ev = reinterpret_cast<xcb_button_press_event_t*>(e);
            say("x-button %u %u\n", ev->detail, (e->response_type & kEventTypeMask) == XCB_BUTTON_PRESS ? 1u : 0u);
            break;
        }
        default:
            break;
        }
        std::free(e);
    }
    return 0;
}

int show(uint32_t colour, bool brief) {
    xcb_connection_t* c = open_connection();
    if (!c) {
        say("refused\n");
        return 1;
    }
    say("connected\n");
    open_window(c, colour);
    int code = run(c, brief);
    xcb_disconnect(c);
    return code;
}

// The tree's own cookie gets in; a client without it is turned away, through the abstract socket too.
int check_authority() {
    xcb_connection_t* own = open_connection();
    say(own ? "own connected\n" : "own refused\n");
    setenv("XAUTHORITY", kNoAuthority, 1);
    xcb_connection_t* stranger = open_connection();
    say(stranger ? "stranger connected\n" : "stranger refused\n");
    if (stranger) xcb_disconnect(stranger);
    if (own) xcb_disconnect(own);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string mode = argc > 1 ? argv[1] : "show";
    uint32_t colour = argc > 2 ? uint32_t(std::strtoul(argv[2], nullptr, 16)) : 0;
    if (mode == "authority") return check_authority();
    // "launcher" starts a brief window in a child and returns at once, as game launchers do.
    if (mode == "launcher") {
        if (fork() == 0) _exit(show(colour, true));
        say("launched\n");
        return 0;
    }
    return show(colour, false);
}
