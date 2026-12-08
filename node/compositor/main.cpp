// davinci-compositor [--size WxH] -- APP [ARGS...]: one app's own headless compositor; it ends when the app ends.
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "davinci/process/display.hpp"
#include "wlr.hpp"

// glibc 2.39's header lacks C linkage.
extern "C" {
#include <sys/pidfd.h>
}

extern char** environ;

namespace {

namespace display = dv::process::display;

constexpr int kDefaultWidth = 1280;
constexpr int kDefaultHeight = 720;
constexpr int kRefreshMilliHz = 60000;
constexpr int kCompositorVersion = 6;
constexpr int kXdgShellVersion = 6;
constexpr int kExitSignalBase = 128;
constexpr size_t kMessageMax = 256;
constexpr uint64_t kLinearModifier = 0;

// A wl_listener bound to a callback; the listener comes first so a Hook can be found from it.
struct Hook {
    wl_listener listener{};
    void (*fn)(void* self, void* data) = nullptr;
    void* self = nullptr;

    void connect(wl_signal* signal, void* owner, void (*callback)(void*, void*)) {
        self = owner;
        fn = callback;
        listener.notify = [](wl_listener* l, void* data) {
            Hook* h = reinterpret_cast<Hook*>(l);
            h->fn(h->self, data);
        };
        wl_signal_add(signal, &listener);
    }
    void disconnect() {
        if (fn) wl_list_remove(&listener.link);
        fn = nullptr;
    }
    ~Hook() { disconnect(); }
};

uint32_t now_ms() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint32_t(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

class Compositor;

// One xdg toplevel, kept the size of the output.
struct View {
    Compositor* compositor = nullptr;
    wlr_xdg_toplevel* toplevel = nullptr;
    wlr_scene_tree* tree = nullptr;
    Hook commit, map, destroy;
};

class Compositor {
public:
    bool start(int width, int height);
    bool spawn(char** app);
    void run() { wl_display_run(display_); }
    int exit_code() const { return exit_code_; }
    ~Compositor();

private:
    void on_new_output(wlr_output* output);
    void on_frame();
    void on_output_commit(wlr_output_event_commit* event);
    void on_new_toplevel(wlr_xdg_toplevel* toplevel);
    void on_view_commit(View& v);
    void on_view_map(View& v);
    void on_view_destroy(View& v);
    void on_child_exit();
    void on_display_readable();
    void export_frame(wlr_buffer* buffer, const pixman_region32_t* damage);
    void release_frame(uint64_t sequence);
    void resize(uint32_t width, uint32_t height);
    void pointer_motion(const display::PointerMotion& m);
    void key(const display::Key& k);
    bool make_keyboard();

    wl_display* display_ = nullptr;
    wlr_backend* backend_ = nullptr;
    wlr_renderer* renderer_ = nullptr;
    wlr_allocator* allocator_ = nullptr;
    wlr_compositor* compositor_ = nullptr;
    wlr_scene* scene_ = nullptr;
    wlr_output_layout* layout_ = nullptr;
    wlr_scene_output_layout* scene_layout_ = nullptr;
    wlr_output* output_ = nullptr;
    wlr_scene_output* scene_output_ = nullptr;
    wlr_xdg_shell* xdg_shell_ = nullptr;
    wlr_seat* seat_ = nullptr;
    wlr_keyboard keyboard_{};
    int width_ = kDefaultWidth, height_ = kDefaultHeight;
    int display_fd_ = -1;
    int child_pidfd_ = -1;
    int exit_code_ = 0;
    uint64_t sequence_ = 0;
    std::map<uint64_t, wlr_buffer*> in_flight_;
    std::list<std::unique_ptr<View>> views_;
    Hook new_output_, frame_, output_commit_, new_toplevel_;
};

const wlr_keyboard_impl kKeyboardImpl = {"davinci-keyboard", nullptr};

bool Compositor::start(int width, int height) {
    width_ = width;
    height_ = height;
    display_ = wl_display_create();
    wl_event_loop* loop = wl_display_get_event_loop(display_);
    backend_ = wlr_headless_backend_create(loop);
    if (!backend_) return false;
    renderer_ = wlr_renderer_autocreate(backend_);
    if (!renderer_) return false;
    wlr_renderer_init_wl_display(renderer_, display_);
    allocator_ = wlr_allocator_autocreate(backend_, renderer_);
    if (!allocator_) return false;

    compositor_ = wlr_compositor_create(display_, kCompositorVersion, renderer_);
    wlr_subcompositor_create(display_);
    wlr_data_device_manager_create(display_);
    wlr_relative_pointer_manager_v1_create(display_);
    wlr_pointer_constraints_v1_create(display_);
    wlr_tablet_v2_create(display_);
    wlr_text_input_manager_v3_create(display_);

    scene_ = wlr_scene_create();
    layout_ = wlr_output_layout_create(display_);
    scene_layout_ = wlr_scene_attach_output_layout(scene_, layout_);
    xdg_shell_ = wlr_xdg_shell_create(display_, kXdgShellVersion);
    new_toplevel_.connect(&xdg_shell_->events.new_toplevel, this,
                          [](void* s, void* d) { static_cast<Compositor*>(s)->on_new_toplevel(static_cast<wlr_xdg_toplevel*>(d)); });

    seat_ = wlr_seat_create(display_, "seat0");
    wlr_seat_set_capabilities(seat_, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (!make_keyboard()) return false;

    new_output_.connect(&backend_->events.new_output, this,
                        [](void* s, void* d) { static_cast<Compositor*>(s)->on_new_output(static_cast<wlr_output*>(d)); });
    if (!wlr_backend_start(backend_)) return false;
    wlr_headless_add_output(backend_, unsigned(width_), unsigned(height_));

    if (const char* fd = std::getenv(display::kChannelEnv)) {
        display_fd_ = std::atoi(fd);
        wl_event_loop_add_fd(loop, display_fd_, WL_EVENT_READABLE,
                             [](int, uint32_t, void* s) { static_cast<Compositor*>(s)->on_display_readable(); return 0; }, this);
    }
    auto terminate = [](int, void* d) { wl_display_terminate(static_cast<wl_display*>(d)); return 0; };
    wl_event_loop_add_signal(loop, SIGTERM, terminate, display_);
    wl_event_loop_add_signal(loop, SIGINT, terminate, display_);
    return true;
}

bool Compositor::make_keyboard() {
    wlr_keyboard_init(&keyboard_, &kKeyboardImpl, "davinci-keyboard");
    xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_keymap* keymap = ctx ? xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
    bool ok = keymap && wlr_keyboard_set_keymap(&keyboard_, keymap);
    if (keymap) xkb_keymap_unref(keymap);
    if (ctx) xkb_context_unref(ctx);
    if (ok) wlr_seat_set_keyboard(seat_, &keyboard_);
    return ok;
}

bool Compositor::spawn(char** app) {
    const char* socket = wl_display_add_socket_auto(display_);
    if (!socket) return false;
    setenv("WAYLAND_DISPLAY", socket, 1);
    unsetenv("DISPLAY");
    unsetenv(display::kChannelEnv);
    int pidfd = -1;
    if (pidfd_spawnp(&pidfd, app[0], nullptr, nullptr, app, environ) != 0) return false;
    child_pidfd_ = pidfd;
    wl_event_loop_add_fd(wl_display_get_event_loop(display_), pidfd, WL_EVENT_READABLE,
                         [](int, uint32_t, void* s) { static_cast<Compositor*>(s)->on_child_exit(); return 0; }, this);
    return true;
}

void Compositor::on_child_exit() {
    siginfo_t info{};
    if (waitid(P_PIDFD, child_pidfd_, &info, WEXITED | WNOHANG) != 0 || info.si_pid == 0) return;
    exit_code_ = info.si_code == CLD_EXITED ? info.si_status : kExitSignalBase + info.si_status;
    wl_display_terminate(display_);
}

void Compositor::on_new_output(wlr_output* output) {
    if (output_) return;
    output_ = output;
    wlr_output_init_render(output, allocator_, renderer_);
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, width_, height_, kRefreshMilliHz);
    wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    frame_.connect(&output->events.frame, this, [](void* s, void*) { static_cast<Compositor*>(s)->on_frame(); });
    output_commit_.connect(&output->events.commit, this, [](void* s, void* d) {
        static_cast<Compositor*>(s)->on_output_commit(static_cast<wlr_output_event_commit*>(d));
    });
    wlr_output_layout_output* placed = wlr_output_layout_add_auto(layout_, output);
    scene_output_ = wlr_scene_output_create(scene_, output);
    wlr_scene_output_layout_add_output(scene_layout_, placed, scene_output_);
}

void Compositor::on_frame() {
    wlr_scene_output_commit(scene_output_, nullptr);
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(scene_output_, &now);
}

void Compositor::on_output_commit(wlr_output_event_commit* event) {
    const wlr_output_state* state = event->state;
    if (!(state->committed & WLR_OUTPUT_STATE_BUFFER) || !state->buffer) return;
    export_frame(state->buffer, (state->committed & WLR_OUTPUT_STATE_DAMAGE) ? &state->damage : nullptr);
}

// Sends the committed buffer itself, so the node reads the app's pixels with no copy.
void Compositor::export_frame(wlr_buffer* buffer, const pixman_region32_t* damage) {
    if (display_fd_ < 0 || in_flight_.size() >= display::kMaxFramesInFlight) return;
    display::Frame f;
    std::vector<int> fds;
    wlr_dmabuf_attributes dma{};
    wlr_shm_attributes shm{};
    if (wlr_buffer_get_dmabuf(buffer, &dma)) {
        f.width = uint32_t(dma.width);
        f.height = uint32_t(dma.height);
        f.format = dma.format;
        f.modifier = dma.modifier;
        f.planes = uint32_t(dma.n_planes);
        for (int i = 0; i < dma.n_planes; ++i) {
            fds.push_back(dma.fd[i]);
            f.offsets[i] = dma.offset[i];
            f.strides[i] = dma.stride[i];
        }
    } else if (wlr_buffer_get_shm(buffer, &shm)) {
        f.width = uint32_t(shm.width);
        f.height = uint32_t(shm.height);
        f.format = shm.format;
        f.modifier = kLinearModifier;
        f.planes = 1;
        f.offsets[0] = uint32_t(shm.offset);
        f.strides[0] = uint32_t(shm.stride);
        f.shared_memory = 1;
        fds.push_back(shm.fd);
    } else {
        return;
    }
    if (damage) {
        const pixman_box32_t* box = pixman_region32_extents(damage);
        f.damage_x = box->x1;
        f.damage_y = box->y1;
        f.damage_width = box->x2 - box->x1;
        f.damage_height = box->y2 - box->y1;
    }
    f.sequence = ++sequence_;

    iovec iov{&f, sizeof(f)};
    char control[CMSG_SPACE(sizeof(int) * display::kMaxPlanes)] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * fds.size());
    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
    std::memcpy(CMSG_DATA(cmsg), fds.data(), sizeof(int) * fds.size());
    if (sendmsg(display_fd_, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(sizeof(f))) in_flight_[f.sequence] = wlr_buffer_lock(buffer);
}

void Compositor::release_frame(uint64_t sequence) {
    auto it = in_flight_.find(sequence);
    if (it == in_flight_.end()) return;
    wlr_buffer_unlock(it->second);
    in_flight_.erase(it);
}

void Compositor::on_display_readable() {
    char buf[kMessageMax];
    for (;;) {
        ssize_t n = recv(display_fd_, buf, sizeof(buf), MSG_DONTWAIT);
        if (n == 0) {
            wl_display_terminate(display_);
            return;
        }
        if (n < ssize_t(sizeof(display::Header))) return;
        display::Header h;
        std::memcpy(&h, buf, sizeof(h));
        if (h.size != size_t(n)) continue;
        switch (h.kind) {
        case display::Kind::FrameDone: {
            display::FrameDone m;
            std::memcpy(&m, buf, sizeof(m));
            release_frame(m.sequence);
            break;
        }
        case display::Kind::Resize: {
            display::Resize m;
            std::memcpy(&m, buf, sizeof(m));
            resize(m.width, m.height);
            break;
        }
        case display::Kind::Key: {
            display::Key m;
            std::memcpy(&m, buf, sizeof(m));
            key(m);
            break;
        }
        case display::Kind::PointerMotion: {
            display::PointerMotion m;
            std::memcpy(&m, buf, sizeof(m));
            pointer_motion(m);
            break;
        }
        case display::Kind::PointerButton: {
            display::PointerButton m;
            std::memcpy(&m, buf, sizeof(m));
            wlr_seat_pointer_notify_button(seat_, m.time_ms, m.button,
                                           m.pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
            wlr_seat_pointer_notify_frame(seat_);
            break;
        }
        default:
            break;
        }
    }
}

void Compositor::resize(uint32_t width, uint32_t height) {
    if (!output_ || width == 0 || height == 0) return;
    width_ = int(width);
    height_ = int(height);
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_custom_mode(&state, width_, height_, kRefreshMilliHz);
    wlr_output_commit_state(output_, &state);
    wlr_output_state_finish(&state);
    for (auto& v : views_) wlr_xdg_toplevel_set_size(v->toplevel, width_, height_);
}

void Compositor::key(const display::Key& k) {
    wlr_keyboard_key_event ev{};
    ev.time_msec = k.time_ms;
    ev.keycode = k.code;
    ev.update_state = true;
    ev.state = k.pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;
    wlr_keyboard_notify_key(&keyboard_, &ev);
    wlr_seat_keyboard_notify_key(seat_, ev.time_msec, ev.keycode, ev.state);
    wlr_seat_keyboard_notify_modifiers(seat_, &keyboard_.modifiers);
}

void Compositor::pointer_motion(const display::PointerMotion& m) {
    double sx = 0, sy = 0;
    wlr_scene_node* node = wlr_scene_node_at(&scene_->tree.node, m.x, m.y, &sx, &sy);
    wlr_scene_surface* surface = nullptr;
    if (node && node->type == WLR_SCENE_NODE_BUFFER) surface = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
    if (!surface) {
        wlr_seat_pointer_clear_focus(seat_);
        return;
    }
    wlr_seat_pointer_notify_enter(seat_, surface->surface, sx, sy);
    wlr_seat_pointer_notify_motion(seat_, m.time_ms, sx, sy);
    wlr_seat_pointer_notify_frame(seat_);
}

void Compositor::on_new_toplevel(wlr_xdg_toplevel* toplevel) {
    auto v = std::make_unique<View>();
    v->compositor = this;
    v->toplevel = toplevel;
    v->tree = wlr_scene_xdg_surface_create(&scene_->tree, toplevel->base);
    View* view = v.get();
    v->commit.connect(&toplevel->base->surface->events.commit, view, [](void* s, void*) {
        View* vv = static_cast<View*>(s);
        vv->compositor->on_view_commit(*vv);
    });
    v->map.connect(&toplevel->base->surface->events.map, view, [](void* s, void*) {
        View* vv = static_cast<View*>(s);
        vv->compositor->on_view_map(*vv);
    });
    v->destroy.connect(&toplevel->events.destroy, view, [](void* s, void*) {
        View* vv = static_cast<View*>(s);
        vv->compositor->on_view_destroy(*vv);
    });
    views_.push_back(std::move(v));
}

// One output per app: every toplevel is fullscreen at the output's size.
void Compositor::on_view_commit(View& v) {
    if (!v.toplevel->base->initial_commit) return;
    wlr_xdg_toplevel_set_fullscreen(v.toplevel, true);
    wlr_xdg_toplevel_set_size(v.toplevel, width_, height_);
}

void Compositor::on_view_map(View& v) {
    wlr_seat_keyboard_notify_enter(seat_, v.toplevel->base->surface, keyboard_.keycodes, keyboard_.num_keycodes,
                                   &keyboard_.modifiers);
}

void Compositor::on_view_destroy(View& v) {
    views_.remove_if([&](const std::unique_ptr<View>& p) { return p.get() == &v; });
}

Compositor::~Compositor() {
    for (auto& [seq, buffer] : in_flight_) wlr_buffer_unlock(buffer);
    if (display_) {
        wl_display_destroy_clients(display_);
        views_.clear();
        new_toplevel_.disconnect();
        new_output_.disconnect();
        frame_.disconnect();
        output_commit_.disconnect();
        if (backend_) wlr_backend_destroy(backend_);
        if (scene_) wlr_scene_node_destroy(&scene_->tree.node);
        if (allocator_) wlr_allocator_destroy(allocator_);
        if (renderer_) wlr_renderer_destroy(renderer_);
        wl_display_destroy(display_);
    }
    if (child_pidfd_ >= 0) close(child_pidfd_);
}

bool parse_size(const char* text, int& width, int& height) {
    return std::sscanf(text, "%dx%d", &width, &height) == 2 && width > 0 && height > 0;
}

} // namespace

int main(int argc, char** argv) {
    int width = kDefaultWidth, height = kDefaultHeight;
    int app = 1;
    for (; app < argc && std::strcmp(argv[app], "--") != 0; ++app) {
        if (std::strcmp(argv[app], "--size") == 0 && app + 1 < argc && parse_size(argv[app + 1], width, height)) ++app;
    }
    if (app + 1 >= argc) {
        std::fprintf(stderr, "usage: davinci-compositor [--size WxH] -- APP [ARGS...]\n");
        return 2;
    }
    wlr_log_init(WLR_ERROR, nullptr);
    Compositor c;
    if (!c.start(width, height) || !c.spawn(argv + app + 1)) {
        std::fprintf(stderr, "davinci-compositor: cannot start\n");
        return 1;
    }
    c.run();
    return c.exit_code();
}
