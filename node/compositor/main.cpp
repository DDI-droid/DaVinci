// davinci-compositor [--size WxH] [--outlives-app] -- APP [ARGS...]: one app's own headless compositor.
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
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

extern char** environ;

namespace {

namespace display = dv::process::display;
using Clock = std::chrono::steady_clock;

constexpr int kDefaultWidth = 1280;
constexpr int kDefaultHeight = 720;
constexpr int kRefreshMilliHz = 60000;
constexpr int kCompositorVersion = 6;
constexpr int kXdgShellVersion = 6;
constexpr int kExitSignalBase = 128;
constexpr int kUsageExit = 2;
constexpr int kStartFailedExit = 1;
constexpr int kFirstUnusedFd = 3;
constexpr size_t kMessageMax = 256;
constexpr uint64_t kLinearModifier = 0;
constexpr const char* kSeatName = "seat0";
constexpr const char* kKeyboardName = "davinci-keyboard";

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

class Compositor;

// One xdg toplevel, kept the size of the output.
struct View {
    Compositor* compositor = nullptr;
    wlr_xdg_toplevel* toplevel = nullptr;
    Hook commit, map, destroy;
};

struct InFlight {
    wlr_buffer* buffer = nullptr;
    Clock::time_point sent;
};

// How the app ended: its exit code, or the signal that killed it.
struct AppStatus {
    int code = 0;
    int signal = 0;
};

class Compositor {
public:
    bool start(int width, int height);
    bool spawn(char** app, bool outlives_app);
    void run() { wl_display_run(display_); }
    AppStatus status() const { return status_; }
    ~Compositor();

private:
    bool make_backend();
    void make_globals();
    bool make_seat();
    bool watch_display_channel();
    bool watch_signals();
    void on_new_output(wlr_output* output);
    void on_frame();
    void on_output_commit(wlr_output_event_commit* event);
    void on_new_toplevel(wlr_xdg_toplevel* toplevel);
    void on_view_commit(View& v);
    void on_view_map(View& v);
    void on_view_destroy(View& v);
    void on_children_exited();
    void on_display_readable();
    void dispatch(const char* buf, size_t n);
    void export_frame(wlr_buffer* buffer, const pixman_region32_t* damage);
    bool describe(wlr_buffer* buffer, display::Frame& f, std::vector<int>& fds);
    bool send_frame(const display::Frame& f, const std::vector<int>& fds);
    void release_frame(uint64_t sequence);
    void release_stale_frames();
    void resize(uint32_t width, uint32_t height);
    bool commit_mode(int width, int height);
    void pointer_motion(const display::PointerMotion& m);
    void pointer_button(const display::PointerButton& b);
    void key(const display::Key& k);

    wl_display* display_ = nullptr;
    wl_event_loop* loop_ = nullptr;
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
    bool keyboard_ready_ = false;
    wl_event_source* release_timer_ = nullptr;
    int width_ = kDefaultWidth, height_ = kDefaultHeight;
    int display_fd_ = -1;
    pid_t app_ = 0;
    bool app_ended_ = false;
    bool outlives_app_ = false;
    AppStatus status_;
    uint64_t sequence_ = 0;
    std::map<uint64_t, InFlight> in_flight_;
    std::list<std::unique_ptr<View>> views_;
    Hook new_output_, frame_, output_commit_, new_toplevel_;
};

const wlr_keyboard_impl kKeyboardImpl = {kKeyboardName, nullptr};

bool Compositor::start(int width, int height) {
    width_ = width;
    height_ = height;
    display_ = wl_display_create();
    loop_ = wl_display_get_event_loop(display_);
    if (!make_backend()) return false;
    make_globals();
    if (!xdg_shell_ || !make_seat()) return false;
    new_output_.connect(&backend_->events.new_output, this,
                        [](void* s, void* d) { static_cast<Compositor*>(s)->on_new_output(static_cast<wlr_output*>(d)); });
    if (!wlr_backend_start(backend_)) return false;
    wlr_headless_add_output(backend_, unsigned(width_), unsigned(height_));
    return output_ && watch_display_channel() && watch_signals();
}

bool Compositor::make_backend() {
    backend_ = wlr_headless_backend_create(loop_);
    if (!backend_) return false;
    renderer_ = wlr_renderer_autocreate(backend_);
    if (!renderer_) return false;
    wlr_renderer_init_wl_display(renderer_, display_);
    allocator_ = wlr_allocator_autocreate(backend_, renderer_);
    return allocator_ != nullptr;
}

// Only the protocols the compositor handles are offered, so apps never pick a path that does nothing.
void Compositor::make_globals() {
    compositor_ = wlr_compositor_create(display_, kCompositorVersion, renderer_);
    wlr_subcompositor_create(display_);
    wlr_data_device_manager_create(display_);
    scene_ = wlr_scene_create();
    layout_ = wlr_output_layout_create(display_);
    scene_layout_ = wlr_scene_attach_output_layout(scene_, layout_);
    xdg_shell_ = wlr_xdg_shell_create(display_, kXdgShellVersion);
    if (!xdg_shell_) return;
    new_toplevel_.connect(&xdg_shell_->events.new_toplevel, this,
                          [](void* s, void* d) { static_cast<Compositor*>(s)->on_new_toplevel(static_cast<wlr_xdg_toplevel*>(d)); });
}

bool Compositor::make_seat() {
    seat_ = wlr_seat_create(display_, kSeatName);
    if (!seat_) return false;
    wlr_seat_set_capabilities(seat_, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    wlr_keyboard_init(&keyboard_, &kKeyboardImpl, kKeyboardName);
    keyboard_ready_ = true;
    xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_keymap* keymap = ctx ? xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
    bool ok = keymap && wlr_keyboard_set_keymap(&keyboard_, keymap);
    if (keymap) xkb_keymap_unref(keymap);
    if (ctx) xkb_context_unref(ctx);
    if (ok) wlr_seat_set_keyboard(seat_, &keyboard_);
    return ok;
}

// The node's end of the display; the app never inherits it.
bool Compositor::watch_display_channel() {
    const char* fd = std::getenv(display::kChannelEnv);
    if (!fd) return true;
    display_fd_ = std::atoi(fd);
    unsetenv(display::kChannelEnv);
    if (fcntl(display_fd_, F_SETFD, FD_CLOEXEC) != 0) return false;
    release_timer_ = wl_event_loop_add_timer(loop_, [](void* s) {
        static_cast<Compositor*>(s)->release_stale_frames();
        return 0;
    }, this);
    return release_timer_ && wl_event_loop_add_fd(loop_, display_fd_, WL_EVENT_READABLE, [](int, uint32_t, void* s) {
        static_cast<Compositor*>(s)->on_display_readable();
        return 0;
    }, this);
}

bool Compositor::watch_signals() {
    auto terminate = [](int, void* d) {
        wl_display_terminate(static_cast<wl_display*>(d));
        return 0;
    };
    auto children = [](int, void* s) {
        static_cast<Compositor*>(s)->on_children_exited();
        return 0;
    };
    return wl_event_loop_add_signal(loop_, SIGTERM, terminate, display_) &&
           wl_event_loop_add_signal(loop_, SIGINT, terminate, display_) &&
           wl_event_loop_add_signal(loop_, SIGCHLD, children, this);
}

// The app starts with default signals and nothing but stdin, stdout and stderr.
bool Compositor::spawn(char** app, bool outlives_app) {
    outlives_app_ = outlives_app;
    // As a subreaper the compositor adopts what a launcher leaves behind, and keeps the display while any of it runs.
    if (outlives_app && prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) return false;
    const char* socket = wl_display_add_socket_auto(display_);
    if (!socket) return false;
    setenv("WAYLAND_DISPLAY", socket, 1);
    unsetenv("DISPLAY");
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    sigdelset(&all, SIGKILL);
    sigdelset(&all, SIGSTOP);
    int rc = posix_spawn_file_actions_addclosefrom_np(&actions, kFirstUnusedFd);
    if (rc == 0) rc = posix_spawnattr_setsigmask(&attr, &none);
    if (rc == 0) rc = posix_spawnattr_setsigdefault(&attr, &all);
    if (rc == 0) rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    if (rc == 0) rc = posix_spawnp(&app_, app[0], &actions, &attr, app, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    return rc == 0;
}

void Compositor::on_children_exited() {
    for (;;) {
        siginfo_t info{};
        if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG) != 0) {
            // No child is left: a display kept for what the app started is done.
            if (errno == ECHILD) wl_display_terminate(display_);
            return;
        }
        if (info.si_pid == 0) return;
        if (info.si_pid != app_) continue;
        app_ended_ = true;
        status_ = info.si_code == CLD_EXITED ? AppStatus{info.si_status, 0} : AppStatus{0, info.si_status};
        if (!outlives_app_) wl_display_terminate(display_);
    }
}

void Compositor::on_new_output(wlr_output* output) {
    if (output_) return;
    output_ = output;
    wlr_output_init_render(output, allocator_, renderer_);
    if (!commit_mode(width_, height_)) return;
    frame_.connect(&output->events.frame, this, [](void* s, void*) { static_cast<Compositor*>(s)->on_frame(); });
    output_commit_.connect(&output->events.commit, this, [](void* s, void* d) {
        static_cast<Compositor*>(s)->on_output_commit(static_cast<wlr_output_event_commit*>(d));
    });
    wlr_output_layout_output* placed = wlr_output_layout_add_auto(layout_, output);
    scene_output_ = wlr_scene_output_create(scene_, output);
    wlr_scene_output_layout_add_output(scene_layout_, placed, scene_output_);
}

bool Compositor::commit_mode(int width, int height) {
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, width, height, kRefreshMilliHz);
    bool ok = wlr_output_commit_state(output_, &state);
    wlr_output_state_finish(&state);
    return ok;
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
    if (!describe(buffer, f, fds)) return;
    if (damage) {
        const pixman_box32_t* box = pixman_region32_extents(damage);
        f.damage_x = box->x1;
        f.damage_y = box->y1;
        f.damage_width = box->x2 - box->x1;
        f.damage_height = box->y2 - box->y1;
    }
    f.sequence = ++sequence_;
    if (!send_frame(f, fds)) return;
    in_flight_[f.sequence] = {wlr_buffer_lock(buffer), Clock::now()};
    if (in_flight_.size() == 1) wl_event_source_timer_update(release_timer_, int(display::kFrameDoneTimeout.count()));
}

bool Compositor::describe(wlr_buffer* buffer, display::Frame& f, std::vector<int>& fds) {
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
        return true;
    }
    if (!wlr_buffer_get_shm(buffer, &shm)) return false;
    f.width = uint32_t(shm.width);
    f.height = uint32_t(shm.height);
    f.format = shm.format;
    f.modifier = kLinearModifier;
    f.planes = 1;
    f.offsets[0] = uint32_t(shm.offset);
    f.strides[0] = uint32_t(shm.stride);
    f.shared_memory = 1;
    fds.push_back(shm.fd);
    return true;
}

bool Compositor::send_frame(const display::Frame& f, const std::vector<int>& fds) {
    iovec iov{const_cast<display::Frame*>(&f), sizeof(f)};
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
    return sendmsg(display_fd_, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == ssize_t(sizeof(f));
}

void Compositor::release_frame(uint64_t sequence) {
    auto it = in_flight_.find(sequence);
    if (it == in_flight_.end()) return;
    wlr_buffer_unlock(it->second.buffer);
    in_flight_.erase(it);
}

// The app's buffers go back to it once the node has had them long enough, returned or not.
void Compositor::release_stale_frames() {
    auto expired = Clock::now() - display::kFrameDoneTimeout;
    for (auto it = in_flight_.begin(); it != in_flight_.end();) {
        if (it->second.sent > expired) {
            ++it;
            continue;
        }
        wlr_buffer_unlock(it->second.buffer);
        it = in_flight_.erase(it);
    }
    if (!in_flight_.empty()) wl_event_source_timer_update(release_timer_, int(display::kFrameDoneTimeout.count()));
}

void Compositor::on_display_readable() {
    char buf[kMessageMax];
    for (;;) {
        ssize_t n = recv(display_fd_, buf, sizeof(buf), MSG_DONTWAIT);
        if (n == 0) {
            status_ = {display::kDisplayClosedExit, 0};
            wl_display_terminate(display_);
            return;
        }
        if (n < 0) return;
        dispatch(buf, size_t(n));
    }
}

// Each message is taken only at its exact size; anything else is dropped.
template <class M>
bool take(const char* buf, size_t n, M& m) {
    if (n != sizeof(M)) return false;
    std::memcpy(&m, buf, sizeof(M));
    return m.header.size == sizeof(M);
}

void Compositor::dispatch(const char* buf, size_t n) {
    if (n < sizeof(display::Header)) return;
    display::Header h;
    std::memcpy(&h, buf, sizeof(h));
    display::FrameDone done;
    display::Resize size;
    display::Key k;
    display::PointerMotion motion;
    display::PointerButton button;
    switch (h.kind) {
    case display::Kind::FrameDone:
        if (take(buf, n, done)) release_frame(done.sequence);
        break;
    case display::Kind::Resize:
        if (take(buf, n, size)) resize(size.width, size.height);
        break;
    case display::Kind::Key:
        if (take(buf, n, k)) key(k);
        break;
    case display::Kind::PointerMotion:
        if (take(buf, n, motion)) pointer_motion(motion);
        break;
    case display::Kind::PointerButton:
        if (take(buf, n, button)) pointer_button(button);
        break;
    default:
        break;
    }
}

void Compositor::resize(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0 || width > display::kMaxDimension || height > display::kMaxDimension) return;
    if (!commit_mode(int(width), int(height))) return;
    width_ = int(width);
    height_ = int(height);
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

void Compositor::pointer_button(const display::PointerButton& b) {
    wlr_seat_pointer_notify_button(seat_, b.time_ms, b.button,
                                   b.pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
    wlr_seat_pointer_notify_frame(seat_);
}

void Compositor::on_new_toplevel(wlr_xdg_toplevel* toplevel) {
    auto v = std::make_unique<View>();
    v->compositor = this;
    v->toplevel = toplevel;
    wlr_scene_xdg_surface_create(&scene_->tree, toplevel->base);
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
    for (auto& [seq, frame] : in_flight_) wlr_buffer_unlock(frame.buffer);
    if (!display_) return;
    wl_display_destroy_clients(display_);
    views_.clear();
    new_toplevel_.disconnect();
    new_output_.disconnect();
    frame_.disconnect();
    output_commit_.disconnect();
    if (keyboard_ready_) wlr_keyboard_finish(&keyboard_);
    if (backend_) wlr_backend_destroy(backend_);
    if (scene_) wlr_scene_node_destroy(&scene_->tree.node);
    if (allocator_) wlr_allocator_destroy(allocator_);
    if (renderer_) wlr_renderer_destroy(renderer_);
    wl_display_destroy(display_);
}

bool parse_size(const char* text, int& width, int& height) {
    return std::sscanf(text, "%dx%d", &width, &height) == 2 && width > 0 && height > 0 &&
           width <= int(display::kMaxDimension) && height <= int(display::kMaxDimension);
}

// Ends the way the app ended, so the supervisor sees the app's own signal or code.
[[noreturn]] void exit_like(AppStatus s) {
    if (s.signal) {
        sigset_t one;
        sigemptyset(&one);
        sigaddset(&one, s.signal);
        signal(s.signal, SIG_DFL);
        sigprocmask(SIG_UNBLOCK, &one, nullptr);
        raise(s.signal);
    }
    std::exit(s.signal ? kExitSignalBase + s.signal : s.code);
}

} // namespace

int main(int argc, char** argv) {
    int width = kDefaultWidth, height = kDefaultHeight;
    bool outlives_app = false;
    int app = 1;
    for (; app < argc && std::strcmp(argv[app], "--") != 0; ++app) {
        if (std::strcmp(argv[app], "--size") == 0 && app + 1 < argc && parse_size(argv[app + 1], width, height)) ++app;
        else if (std::strcmp(argv[app], "--outlives-app") == 0) outlives_app = true;
    }
    if (app + 1 >= argc) {
        std::fprintf(stderr, "usage: davinci-compositor [--size WxH] [--outlives-app] -- APP [ARGS...]\n");
        return kUsageExit;
    }
    wlr_log_init(WLR_ERROR, nullptr);
    AppStatus status;
    {
        Compositor c;
        if (!c.start(width, height) || !c.spawn(argv + app + 1, outlives_app)) {
            std::fprintf(stderr, "davinci-compositor: cannot start\n");
            return kStartFailedExit;
        }
        c.run();
        status = c.status();
    }
    exit_like(status);
}
