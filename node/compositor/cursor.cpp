#include "cursor.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <ctime>
#include <vector>

namespace dv::compositor {

namespace display = dv::process::display;

namespace {
constexpr uint32_t kCursorShapeVersion = 2;
static_assert(uint32_t(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE) == display::kLastCursorShape);
} // namespace

bool Cursor::start(Server& server) {
    server_ = &server;
    shapes_ = wlr_cursor_shape_manager_v1_create(server.display, kCursorShapeVersion);
    if (!shapes_) return false;
    bind<&Cursor::on_set_cursor>(set_cursor_, &server.seat->events.request_set_cursor, this);
    bind<&Cursor::on_set_shape>(set_shape_, &shapes_->events.request_set_shape, this);
    return true;
}

void Cursor::stop() {
    follow(nullptr, 0, 0);
    set_cursor_.disconnect();
    set_shape_.disconnect();
}

// Only the app under the pointer sets the cursor.
void Cursor::on_set_cursor(wlr_seat_pointer_request_set_cursor_event* event) {
    if (event->seat_client != server_->seat->pointer_state.focused_client) return;
    follow(event->surface, event->hotspot_x, event->hotspot_y);
    if (surface_) send_image();
    else send(display::Cursor{});
}

void Cursor::on_set_shape(wlr_cursor_shape_manager_v1_request_set_shape_event* event) {
    if (event->device_type != WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER) return;
    if (event->seat_client != server_->seat->pointer_state.focused_client) return;
    follow(nullptr, 0, 0);
    display::Cursor c;
    c.kind = display::CursorKind::Named;
    c.shape = uint32_t(event->shape);
    send(c);
}

void Cursor::follow(wlr_surface* surface, int32_t hotspot_x, int32_t hotspot_y) {
    commit_.disconnect();
    surface_gone_.disconnect();
    surface_ = surface;
    hotspot_x_ = hotspot_x;
    hotspot_y_ = hotspot_y;
    if (!surface) return;
    bind<&Cursor::on_commit>(commit_, &surface->events.commit, this);
    bind<&Cursor::on_surface_gone>(surface_gone_, &surface->events.destroy, this);
}

// A commit on the cursor surface changes the image; the buffer's offset moves the hotspot the other way.
void Cursor::on_commit() {
    hotspot_x_ -= surface_->current.dx;
    hotspot_y_ -= surface_->current.dy;
    send_image();
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_surface_send_frame_done(surface_, &now);
}

void Cursor::on_surface_gone() { follow(nullptr, 0, 0); }

// The image is copied once into shared memory the node maps; cursors are small and change rarely.
void Cursor::send_image() {
    wlr_texture* texture = wlr_surface_get_texture(surface_);
    if (!texture) {
        send(display::Cursor{});
        return;
    }
    display::Cursor c;
    c.kind = display::CursorKind::Image;
    c.width = std::min(texture->width, display::kMaxCursorSide);
    c.height = std::min(texture->height, display::kMaxCursorSide);
    c.stride = c.width * display::kBytesPerPixel;
    c.scale = uint32_t(std::max(surface_->current.scale, 1));
    c.hotspot_x = std::clamp(hotspot_x_ * int32_t(c.scale), 0, int32_t(c.width) - 1);
    c.hotspot_y = std::clamp(hotspot_y_ * int32_t(c.scale), 0, int32_t(c.height) - 1);
    size_t size = size_t(c.stride) * c.height;
    int fd = memfd_create("dv-cursor", MFD_CLOEXEC);
    if (fd < 0) return;
    void* pixels = ftruncate(fd, off_t(size)) == 0 ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    bool copied = false;
    if (pixels != MAP_FAILED) {
        wlr_texture_read_pixels_options options{pixels, display::kCursorFormat, c.stride, 0, 0, {0, 0, int(c.width), int(c.height)}};
        copied = wlr_texture_read_pixels(texture, &options);
        munmap(pixels, size);
    }
    if (copied) send(c, fd);
    close(fd);
}

void Cursor::send(const display::Cursor& c, int fd) {
    server_->channel.send(c, fd >= 0 ? std::vector<int>{fd} : std::vector<int>{});
}

} // namespace dv::compositor
