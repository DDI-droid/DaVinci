#include "compositor.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

extern char** environ;

namespace dv::compositor {

namespace display = dv::process::display;
using Clock = std::chrono::steady_clock;

namespace {

// The slowest and the fastest output, in frames a second; wlroots counts its delay in whole milliseconds.
constexpr double kLeastRate = 0.1, kMostRate = 1000;
constexpr double kMilliHz = 1000;
// How much input waits for an app that is busy, in place of wayland's 4 KB, past which it throws the app out.
constexpr size_t kWaitingForApp = 1024 * 1024;
constexpr int kCompositorVersion = 6;
constexpr int kXdgShellVersion = 6;
constexpr int kFirstUnusedFd = 3;
constexpr uint64_t kLinearModifier = 0;
constexpr const char* kSeatName = "seat0";
constexpr const char* kXwaylandName = "Xwayland";

template <class... V>
bool finite(V... values) {
    return (std::isfinite(values) && ...);
}

// Input with coordinates is taken only when every number in it is finite.
template <class M>
bool sane(const M&) {
    return true;
}
bool sane(const display::Resize& m) {
    const auto side = [](uint32_t pixels) { return pixels > 0 && pixels <= display::kMaxDimension; };
    return side(m.width) && side(m.height) && finite(m.rate);
}
bool sane(const display::PointerMotion& m) { return finite(m.x, m.y); }
bool sane(const display::PointerRelative& m) { return finite(m.dx, m.dy, m.dx_raw, m.dy_raw); }
bool sane(const display::PointerAxis& m) { return finite(m.dx, m.dy); }
bool sane(const display::Touch& m) { return finite(m.x, m.y); }
bool sane(const display::Pen& m) { return finite(m.x, m.y, m.pressure, m.distance, m.tilt_x, m.tilt_y, m.rotation); }

// Each message is taken only at its exact size and when sane.
template <class M, class Use>
void with(const char* packet, size_t size, Use&& use) {
    if (size != sizeof(M)) return;
    M m;
    std::memcpy(&m, packet, sizeof(M));
    if (sane(m)) use(m);
}

struct Process {
    std::string name;
    pid_t parent = 0;
};

// From /proc/PID/stat, which has the name in parentheses; neither when it has gone.
Process look_up(pid_t pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    std::getline(stat, line);
    const size_t name = line.find('(') + 1, name_end = line.rfind(')');
    if (name_end == std::string::npos) return {};
    Process process{line.substr(name, name_end - name)};
    std::istringstream rest(line.substr(name_end + 1));
    char state = 0;
    rest >> state >> process.parent;
    return process;
}

} // namespace

bool Compositor::start(int width, int height) {
    server_.width = width;
    server_.height = height;
    server_.display = wl_display_create();
    wl_display_set_default_max_buffer_size(server_.display, kWaitingForApp);
    server_.loop = wl_display_get_event_loop(server_.display);
    // Before the graphics driver starts threads, so none of them takes a signal of ours.
    if (!watch_signals()) return false;
    if (!make_backend() || !make_globals() || !make_seat() || !start_input()) return false;
    if (!xwayland_.start(server_, compositor_, keyboard_)) return false;
    bind<&Compositor::on_new_output>(new_output_, &backend_->events.new_output, this);
    if (!wlr_backend_start(backend_)) return false;
    wlr_headless_add_output(backend_, unsigned(width), unsigned(height));
    return output_ && watch_display_channel();
}

bool Compositor::make_backend() {
    backend_ = wlr_headless_backend_create(server_.loop);
    if (!backend_) return false;
    server_.renderer = wlr_renderer_autocreate(backend_);
    if (!server_.renderer) return false;
    wlr_renderer_init_wl_display(server_.renderer, server_.display);
    allocator_ = wlr_allocator_autocreate(backend_, server_.renderer);
    return allocator_ != nullptr;
}

// Every protocol offered is one the compositor handles, so apps never pick a path that does nothing.
bool Compositor::make_globals() {
    compositor_ = wlr_compositor_create(server_.display, kCompositorVersion, server_.renderer);
    wlr_subcompositor_create(server_.display);
    wlr_data_device_manager_create(server_.display);
    server_.scene = wlr_scene_create();
    layout_ = wlr_output_layout_create(server_.display);
    scene_layout_ = wlr_scene_attach_output_layout(server_.scene, layout_);
    xdg_shell_ = wlr_xdg_shell_create(server_.display, kXdgShellVersion);
    if (!compositor_ || !server_.scene || !layout_ || !scene_layout_ || !xdg_shell_) return false;
    bind<&Compositor::on_new_toplevel>(new_toplevel_, &xdg_shell_->events.new_toplevel, this);
    bind<&Compositor::on_new_popup>(new_popup_, &xdg_shell_->events.new_popup, this);
    return true;
}

bool Compositor::make_seat() {
    server_.seat = wlr_seat_create(server_.display, kSeatName);
    if (!server_.seat) return false;
    wlr_seat_set_capabilities(server_.seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_TOUCH);
    return true;
}

bool Compositor::start_input() {
    return keyboard_.start(server_) && text_input_.start(server_, keyboard_) && pointer_.start(server_) &&
           touch_.start(server_, pointer_) && pen_.start(server_, pointer_) && cursor_.start(server_);
}

// Input parts let go of the seat and the protocol globals before the display destroys them.
void Compositor::stop_input() {
    cursor_.stop();
    pen_.stop();
    touch_.stop();
    pointer_.stop();
    text_input_.stop();
    keyboard_.stop();
}

bool Compositor::watch_display_channel() {
    if (!server_.channel.open_from_environment()) return false;
    if (!server_.channel.connected()) return true;
    release_timer_ = wl_event_loop_add_timer(server_.loop, [](void* s) {
        static_cast<Compositor*>(s)->release_stale_frames();
        return 0;
    }, this);
    return release_timer_ && wl_event_loop_add_fd(server_.loop, server_.channel.fd(), WL_EVENT_READABLE, [](int, uint32_t, void* s) {
        static_cast<Compositor*>(s)->on_display_readable();
        return 0;
    }, this);
}

bool Compositor::watch_signals() {
    // A stop signals the whole tree, and an app that is still saving keeps its display until it ends.
    auto stay = [](int, void*) { return 0; };
    auto terminate = [](int, void* d) {
        wl_display_terminate(static_cast<wl_display*>(d));
        return 0;
    };
    auto children = [](int, void* s) {
        static_cast<Compositor*>(s)->on_children_exited();
        return 0;
    };
    return wl_event_loop_add_signal(server_.loop, SIGTERM, stay, nullptr) &&
           wl_event_loop_add_signal(server_.loop, SIGINT, terminate, server_.display) &&
           wl_event_loop_add_signal(server_.loop, SIGCHLD, children, this);
}

namespace {

// The fds this process holds past stdio.
std::vector<int> open_fds() {
    std::vector<int> fds;
    DIR* d = opendir("/proc/self/fd");
    if (!d) return fds;
    int own = dirfd(d);
    while (dirent* e = readdir(d)) {
        int fd = std::atoi(e->d_name);
        if (fd >= kFirstUnusedFd && fd != own) fds.push_back(fd);
    }
    closedir(d);
    std::sort(fds.begin(), fds.end());
    return fds;
}

// File actions that leave the app its channels, at their numbers with close-on-exec cleared, and close the rest.
int pass_only(posix_spawn_file_actions_t& actions, const std::vector<int>& channels) {
    int first_closed = channels.empty() ? kFirstUnusedFd : channels.back() + 1;
    int rc = 0;
    for (int fd = kFirstUnusedFd; rc == 0 && fd < first_closed; ++fd) {
        if (std::binary_search(channels.begin(), channels.end(), fd)) rc = posix_spawn_file_actions_adddup2(&actions, fd, fd);
        else if (fcntl(fd, F_GETFD) >= 0) rc = posix_spawn_file_actions_addclose(&actions, fd);
    }
    return rc == 0 ? posix_spawn_file_actions_addclosefrom_np(&actions, first_closed) : rc;
}

} // namespace

std::vector<int> take_app_channels() {
    const char* display_fd = std::getenv(display::kChannelEnv);
    int own = display_fd ? std::atoi(display_fd) : -1;
    std::vector<int> channels;
    for (int fd : open_fds()) {
        if (fd != own && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0) channels.push_back(fd);
    }
    return channels;
}

// The app starts with default signals and nothing but stdin, stdout, stderr and its channels.
bool Compositor::spawn(char** app, bool outlives_app, const std::vector<int>& channels) {
    outlives_app_ = outlives_app;
    // As a subreaper the compositor adopts what a launcher leaves behind, and keeps the display while any of it runs.
    if (outlives_app && prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) return false;
    const char* socket = wl_display_add_socket_auto(server_.display);
    if (!socket) return false;
    setenv("WAYLAND_DISPLAY", socket, 1);
    unsetenv("DISPLAY");
    if (const char* x_display = xwayland_.display_name()) setenv("DISPLAY", x_display, 1);
    setenv("XAUTHORITY", xwayland_.authority().c_str(), 1);
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    sigdelset(&all, SIGKILL);
    sigdelset(&all, SIGSTOP);
    int rc = pass_only(actions, channels);
    if (rc == 0) rc = posix_spawnattr_setsigmask(&attr, &none);
    if (rc == 0) rc = posix_spawnattr_setsigdefault(&attr, &all);
    if (rc == 0) rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    if (rc == 0) rc = posix_spawnp(&app_, app[0], &actions, &attr, app, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    // Only the app holds its channels from here on, so the node sees when it closes one.
    for (int fd : channels) close(fd);
    return rc == 0;
}

void Compositor::on_children_exited() {
    for (;;) {
        siginfo_t info{};
        if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG) != 0) {
            // No child is left: a display kept for what the app started is done.
            if (errno == ECHILD) wl_display_terminate(server_.display);
            return;
        }
        if (info.si_pid == 0) break;
        if (info.si_pid != app_) continue;
        status_ = info.si_code == CLD_EXITED ? AppStatus{info.si_status, 0} : AppStatus{0, info.si_status};
        if (!outlives_app_) wl_display_terminate(server_.display);
    }
    if (outlives_app_) end_if_only_xwayland_left();
}

// As a subreaper the compositor also adopts Xwayland, which ends with the display, so it never keeps the display alive.
void Compositor::end_if_only_xwayland_left() {
    pid_t self = getpid();
    DIR* proc = opendir("/proc");
    if (!proc) return;
    bool others = false;
    while (dirent* entry = readdir(proc)) {
        const Process process = look_up(std::atoi(entry->d_name));
        if (process.parent == self && process.name != kXwaylandName) {
            others = true;
            break;
        }
    }
    closedir(proc);
    if (!others) wl_display_terminate(server_.display);
}

void Compositor::on_new_output(wlr_output* output) {
    if (output_) return;
    output_ = output;
    wlr_output_init_render(output, allocator_, server_.renderer);
    if (!commit_mode(server_.width, server_.height)) return;
    bind<&Compositor::on_frame>(frame_, &output->events.frame, this);
    bind<&Compositor::on_output_commit>(output_commit_, &output->events.commit, this);
    wlr_output_layout_output* placed = wlr_output_layout_add_auto(layout_, output);
    scene_output_ = wlr_scene_output_create(server_.scene, output);
    wlr_scene_output_layout_add_output(scene_layout_, placed, scene_output_);
}

// With what the app shows drawn at once, as the output would be black until the app draws again.
bool Compositor::commit_mode(int width, int height) {
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, width, height, refresh_);
    if (scene_output_) wlr_scene_output_build_state(scene_output_, &state, nullptr);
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
    export_frame(*state);
}

// Sends the committed buffer itself, so the node reads the app's pixels with no copy.
void Compositor::export_frame(const wlr_output_state& state) {
    left_out_ = in_flight_.size() >= display::kMaxFramesInFlight;
    if (!server_.channel.connected() || left_out_) return;
    display::Frame f;
    std::vector<int> fds;
    if (!describe(state.buffer, f, fds)) return;
    if (state.committed & WLR_OUTPUT_STATE_DAMAGE) {
        const pixman_box32_t* box = pixman_region32_extents(&state.damage);
        f.damage_x = box->x1;
        f.damage_y = box->y1;
        f.damage_width = box->x2 - box->x1;
        f.damage_height = box->y2 - box->y1;
    }
    f.sequence = ++sequence_;
    InFlight& frame = in_flight_[f.sequence];
    frame.compositor = this;
    frame.buffer = wlr_buffer_lock(state.buffer);
    frame.since = Clock::now();
    frame.frame = f;
    frame.fds = fds;
    if (in_flight_.size() == 1) wl_event_source_timer_update(release_timer_, int(display::kFrameDoneTimeout.count()));
    if (f.shared_memory) return frame.send();
    // Readable once the GPU is done: the fence of the renderer, or else the buffer itself, which carries its writers'.
    const bool fenced = state.committed & WLR_OUTPUT_STATE_WAIT_TIMELINE;
    const int fence = fenced ? wlr_drm_syncobj_timeline_export_sync_file(state.wait_timeline, state.wait_point) : -1;
    frame.drawing = wl_event_loop_add_fd(server_.loop, fence < 0 ? fds.front() : fence, WL_EVENT_READABLE, [](int, uint32_t, void* drawn) {
        static_cast<InFlight*>(drawn)->send();
        return 0;
    }, &frame);
    if (fence >= 0) close(fence);
}

void Compositor::InFlight::send() {
    if (drawing) wl_event_source_remove(std::exchange(drawing, nullptr));
    compositor->server_.channel.send(frame, fds);
    if (frame.sequence == 1) compositor->cursor_.send_arrow();
}

Compositor::InFlight::~InFlight() {
    if (drawing) wl_event_source_remove(drawing);
    if (buffer) wlr_buffer_unlock(buffer);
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

void Compositor::release_frame(uint64_t sequence) {
    in_flight_.erase(sequence);
    if (!std::exchange(left_out_, false)) return;
    wlr_damage_ring_add_whole(&scene_output_->damage_ring);
    wlr_output_schedule_frame(output_);
}

// The app's buffers go back to it once the node has had them long enough, returned or not.
void Compositor::release_stale_frames() {
    auto expired = Clock::now() - display::kFrameDoneTimeout;
    std::erase_if(in_flight_, [&](const auto& frame) { return frame.second.since <= expired; });
    if (!in_flight_.empty()) wl_event_source_timer_update(release_timer_, int(display::kFrameDoneTimeout.count()));
}

void Compositor::on_display_readable() {
    bool open = server_.channel.drain([this](const char* packet, size_t size) { dispatch(packet, size); });
    if (open) return;
    status_ = {display::kDisplayClosedExit, 0};
    wl_display_terminate(server_.display);
}

void Compositor::dispatch(const char* packet, size_t size) {
    if (size < sizeof(display::Header)) return;
    display::Header h;
    std::memcpy(&h, packet, sizeof(h));
    if (h.size != size) return;
    switch (h.kind) {
    case display::Kind::FrameDone:
        with<display::FrameDone>(packet, size, [&](const auto& m) { release_frame(m.sequence); });
        break;
    case display::Kind::Resize:
        with<display::Resize>(packet, size, [&](const auto& m) { resize(m); });
        break;
    case display::Kind::Key:
        with<display::Key>(packet, size, [&](const auto& m) { keyboard_.key(m); });
        break;
    case display::Kind::Keymap:
        with<display::Keymap>(packet, size, [&](const auto& m) { keyboard_.set_layout(m); });
        break;
    case display::Kind::Text:
        if (auto edit = display::parse_text(packet, size)) text_input_.edit(*edit, now_ms());
        break;
    case display::Kind::PointerMotion:
        with<display::PointerMotion>(packet, size, [&](const auto& m) { pointer_.motion(m); });
        break;
    case display::Kind::PointerButton:
        with<display::PointerButton>(packet, size, [&](const auto& m) { pointer_.button(m); });
        break;
    case display::Kind::PointerRelative:
        with<display::PointerRelative>(packet, size, [&](const auto& m) { pointer_.relative(m); });
        break;
    case display::Kind::PointerAxis:
        with<display::PointerAxis>(packet, size, [&](const auto& m) { pointer_.axis(m); });
        break;
    case display::Kind::Touch:
        with<display::Touch>(packet, size, [&](const auto& m) { touch_.contact(m); });
        break;
    case display::Kind::Pen:
        with<display::Pen>(packet, size, [&](const auto& m) { pen_.update(m); });
        break;
    default:
        break;
    }
}

void Compositor::resize(const display::Resize& m) {
    const int width = int(m.width), height = int(m.height), refresh = int(std::lround(std::clamp(m.rate, kLeastRate, kMostRate) * kMilliHz));
    const bool same_size = width == server_.width && height == server_.height;
    if (same_size && refresh == refresh_) return;
    const int was = std::exchange(refresh_, refresh);
    if (!commit_mode(width, height)) refresh_ = was;
    else if (!same_size) take_size(width, height);
}

void Compositor::take_size(int width, int height) {
    server_.width = width;
    server_.height = height;
    for (auto& v : views_) wlr_xdg_toplevel_set_size(v->toplevel, server_.width, server_.height);
    xwayland_.resize();
}

void Compositor::on_new_toplevel(wlr_xdg_toplevel* toplevel) {
    auto v = std::make_unique<View>();
    v->compositor = this;
    v->toplevel = toplevel;
    toplevel->base->data = wlr_scene_xdg_surface_create(&server_.scene->tree, toplevel->base);
    bind<&View::on_commit>(v->commit, &toplevel->base->surface->events.commit, v.get());
    bind<&View::on_map>(v->map, &toplevel->base->surface->events.map, v.get());
    bind<&View::on_destroy>(v->destroy, &toplevel->events.destroy, v.get());
    views_.push_back(std::move(v));
}

// One output per app: every toplevel is fullscreen at the output's size.
void Compositor::View::on_commit() {
    if (!toplevel->base->initial_commit) return;
    wlr_xdg_toplevel_set_fullscreen(toplevel, true);
    wlr_xdg_toplevel_set_size(toplevel, compositor->server_.width, compositor->server_.height);
}

void Compositor::View::on_map() { compositor->keyboard_.focus(toplevel->base->surface); }

void Compositor::forget(View* view) {
    views_.remove_if([&](const std::unique_ptr<View>& p) { return p.get() == view; });
}

void Compositor::on_new_popup(wlr_xdg_popup* popup) {
    wlr_xdg_surface* parent = popup->parent ? wlr_xdg_surface_try_from_wlr_surface(popup->parent) : nullptr;
    auto* parent_tree = parent ? static_cast<wlr_scene_tree*>(parent->data) : nullptr;
    if (!parent_tree) return;
    popup->base->data = wlr_scene_xdg_surface_create(parent_tree, popup->base);
    auto p = std::make_unique<Popup>();
    p->compositor = this;
    p->popup = popup;
    bind<&Popup::on_commit>(p->commit, &popup->base->surface->events.commit, p.get());
    bind<&Popup::on_destroy>(p->destroy, &popup->events.destroy, p.get());
    popups_.push_back(std::move(p));
}

void Compositor::Popup::on_commit() {
    if (!popup->base->initial_commit) return;
    wlr_box output{0, 0, compositor->server_.width, compositor->server_.height};
    wlr_xdg_popup_unconstrain_from_box(popup, &output);
    wlr_xdg_surface_schedule_configure(popup->base);
}

void Compositor::forget(Popup* popup) {
    popups_.remove_if([&](const std::unique_ptr<Popup>& p) { return p.get() == popup; });
}

Compositor::~Compositor() {
    in_flight_.clear();
    if (!server_.display) return;
    xwayland_.stop();
    wl_display_destroy_clients(server_.display);
    views_.clear();
    popups_.clear();
    stop_input();
    new_toplevel_.disconnect();
    new_popup_.disconnect();
    new_output_.disconnect();
    frame_.disconnect();
    output_commit_.disconnect();
    if (backend_) wlr_backend_destroy(backend_);
    if (server_.scene) wlr_scene_node_destroy(&server_.scene->tree.node);
    if (allocator_) wlr_allocator_destroy(allocator_);
    if (server_.renderer) wlr_renderer_destroy(server_.renderer);
    wl_display_destroy(server_.display);
}

} // namespace dv::compositor
