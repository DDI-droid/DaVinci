#include "xwayland.hpp"

#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <vector>

namespace dv::compositor {

namespace {

constexpr uint32_t kShellVersion = 1;
// Seconds Xwayland stays after its last X client leaves, as wlroots' own lazy default.
constexpr int kTerminateDelay = 10;
constexpr const char* kAuthorityTemplate = "/davinci-xauthority-XXXXXX";
// Xauthority entries: FamilyWild matches any address and display; the cookie is 16 random bytes, as mutter writes.
constexpr uint16_t kFamilyWild = 65535;
constexpr const char* kCookieName = "MIT-MAGIC-COOKIE-1";
constexpr size_t kCookieBytes = 16;
constexpr unsigned kByteBits = 8;
constexpr unsigned kByteMask = 0xFF;

// One Xauthority entry in libXau's format: each field a big-endian 16-bit length, then its bytes.
std::string authority_entry(const unsigned char* cookie) {
    std::string out;
    auto length = [&](size_t n) {
        out.push_back(char((n >> kByteBits) & kByteMask));
        out.push_back(char(n & kByteMask));
    };
    auto field = [&](const char* data, size_t n) {
        length(n);
        out.append(data, n);
    };
    length(kFamilyWild);
    field("", 0); // address
    field("", 0); // display number
    field(kCookieName, std::strlen(kCookieName));
    field(reinterpret_cast<const char*>(cookie), kCookieBytes);
    return out;
}

} // namespace

bool Xwayland::start(Server& server, wlr_compositor* compositor, Keyboard& keyboard) {
    server_ = &server;
    keyboard_ = &keyboard;
    if (!write_authority()) return false;
    shell_ = wlr_xwayland_shell_v1_create(server.display, kShellVersion);
    if (!shell_) return false;
    wlr_xwayland_server_options options{};
    options.lazy = true;
    options.enable_wm = true;
    options.terminate_delay = kTerminateDelay;
    options.auth_file = authority_.c_str();
    xserver_ = wlr_xwayland_server_create(server.display, &options);
    if (!xserver_) return true; // no Xwayland on this machine: Wayland apps still run
    xwayland_ = wlr_xwayland_create_with_server(server.display, compositor, xserver_);
    if (!xwayland_) return false;
    xwayland_->shell_v1 = shell_;
    wlr_xwayland_set_seat(xwayland_, server.seat);
    bind<&Xwayland::on_new_surface>(new_surface_, &xwayland_->events.new_surface, this);
    return true;
}

// Xwayland goes before the display; it destroys the shell it was given, and the server is ours to destroy.
void Xwayland::stop() {
    windows_.clear();
    new_surface_.disconnect();
    if (xwayland_) wlr_xwayland_destroy(xwayland_);
    else if (shell_) wlr_xwayland_shell_v1_destroy(shell_);
    if (xserver_) wlr_xwayland_server_destroy(xserver_);
    xwayland_ = nullptr;
    xserver_ = nullptr;
    shell_ = nullptr;
    if (!authority_.empty()) unlink(authority_.c_str());
    authority_.clear();
}

// The cookie file lives in the tree's own runtime directory, which no other tree sees.
bool Xwayland::write_authority() {
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (!runtime) return false;
    std::string path = std::string(runtime) + kAuthorityTemplate;
    std::vector<char> name(path.begin(), path.end());
    name.push_back('\0');
    int fd = mkostemp(name.data(), O_CLOEXEC);
    if (fd < 0) return false;
    unsigned char cookie[kCookieBytes];
    bool ok = getrandom(cookie, sizeof(cookie), 0) == ssize_t(sizeof(cookie));
    std::string entry = authority_entry(cookie);
    ok = ok && write(fd, entry.data(), entry.size()) == ssize_t(entry.size());
    close(fd);
    if (!ok) {
        unlink(name.data());
        return false;
    }
    authority_ = name.data();
    return true;
}

pid_t Xwayland::pid() const {
    pid_t pid = 0;
    if (xserver_ && xserver_->client) wl_client_get_credentials(xserver_->client, &pid, nullptr, nullptr);
    return pid;
}

void Xwayland::resize() {
    for (auto& w : windows_) {
        if (!w->xsurface->override_redirect) w->fill_output();
    }
}

void Xwayland::on_new_surface(wlr_xwayland_surface* xsurface) {
    auto w = std::make_unique<Window>();
    w->owner = this;
    w->xsurface = xsurface;
    bind<&Window::on_associate>(w->associate, &xsurface->events.associate, w.get());
    bind<&Window::on_dissociate>(w->dissociate, &xsurface->events.dissociate, w.get());
    bind<&Window::on_destroy>(w->destroy, &xsurface->events.destroy, w.get());
    bind<&Window::on_map_request>(w->map_request, &xsurface->events.map_request, w.get());
    bind<&Window::on_request_configure>(w->request_configure, &xsurface->events.request_configure, w.get());
    bind<&Window::on_set_geometry>(w->set_geometry, &xsurface->events.set_geometry, w.get());
    windows_.push_back(std::move(w));
}

void Xwayland::forget(Window* window) {
    windows_.remove_if([&](const std::unique_ptr<Window>& w) { return w.get() == window; });
}

void Xwayland::Window::on_associate() {
    bind<&Window::on_map>(map, &xsurface->surface->events.map, this);
    bind<&Window::on_unmap>(unmap, &xsurface->surface->events.unmap, this);
}

void Xwayland::Window::on_dissociate() {
    map.disconnect();
    unmap.disconnect();
}

void Xwayland::Window::on_map_request() {
    if (!xsurface->override_redirect) fill_output();
}

void Xwayland::Window::on_request_configure(wlr_xwayland_surface_configure_event* event) {
    if (xsurface->override_redirect) wlr_xwayland_surface_configure(xsurface, event->x, event->y, event->width, event->height);
    else fill_output();
}

void Xwayland::Window::on_set_geometry() {
    if (tree) wlr_scene_node_set_position(&tree->node, xsurface->x, xsurface->y);
}

// One output per app: a managed X window is fullscreen at the output's size, as an xdg toplevel is.
void Xwayland::Window::fill_output() {
    wlr_xwayland_surface_set_fullscreen(xsurface, true);
    wlr_xwayland_surface_configure(xsurface, 0, 0, uint16_t(owner->server_->width), uint16_t(owner->server_->height));
}

void Xwayland::Window::on_map() {
    tree = wlr_scene_subsurface_tree_create(&owner->server_->scene->tree, xsurface->surface);
    if (!tree) return;
    xsurface->data = tree;
    wlr_scene_node_set_position(&tree->node, xsurface->x, xsurface->y);
    if (xsurface->override_redirect) return;
    wlr_xwayland_surface_activate(xsurface, true);
    wlr_xwayland_surface_restack(xsurface, nullptr, XCB_STACK_MODE_ABOVE);
    owner->keyboard_->focus(xsurface->surface);
}

void Xwayland::Window::on_unmap() {
    if (tree) wlr_scene_node_destroy(&tree->node);
    tree = nullptr;
    xsurface->data = nullptr;
}

} // namespace dv::compositor
