#pragma once
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "davinci/process/fd.hpp"

// Messages between the node and an app's compositor on the "display" channel: packets, buffers as fds by SCM_RIGHTS.
namespace dv::process::display {

constexpr const char* kChannelName = "display";
constexpr const char* kChannelEnv = "DAVINCI_DISPLAY_FD";
constexpr uint32_t kMaxPlanes = 4;
// Frames the compositor keeps locked for the node at once; past it, it waits for FrameDone.
constexpr uint32_t kMaxFramesInFlight = 3;
// A frame the node has not returned by then is released anyway, so the app's own buffers are never held for good.
constexpr std::chrono::milliseconds kFrameDoneTimeout{1000};
// The largest output side either end accepts, in pixels.
constexpr uint32_t kMaxDimension = 16384;
// The compositor's exit code when the node closed the channel.
constexpr int kDisplayClosedExit = 3;
// What receive reports once the sender (a compositor, or a process through the Vulkan hook) has closed its end.
constexpr const char* kClosed = "the sender closed the channel";
// The largest cursor image side sent, in buffer pixels.
constexpr uint32_t kMaxCursorSide = 256;
// Named cursors are wp_cursor_shape_device_v1 shapes, 1 (default) to 36 (all_resize) at version 2.
constexpr uint32_t kLastCursorShape = 36;
// The most UTF-8 bytes of commit or composition text in one Text message.
constexpr uint32_t kMaxTextBytes = 4096;
// Room for one XKB name list, with its terminating zero.
constexpr uint32_t kKeymapNameMax = 64;

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24;
}
// The formats the node takes, all of 4 bytes per pixel; a dmabuf that the GPU keeps compressed has more planes than that of its pixels.
constexpr uint32_t kFormats[] = {fourcc('X', 'R', '2', '4'), fourcc('A', 'R', '2', '4'), fourcc('X', 'B', '2', '4'),
                                 fourcc('A', 'B', '2', '4')};
constexpr uint32_t kBytesPerPixel = 4;
constexpr uint32_t kCursorFormat = fourcc('A', 'R', '2', '4');

enum class Kind : uint32_t {
    Frame = 1,          // compositor to node: the output's new contents (M8 surfaces read these)
    FrameDone = 2,      // node to compositor: the buffer of that frame may be reused
    Resize = 3,         // node to compositor: the output's size and rate from now on
    Cursor = 4,         // compositor to node: the cursor the app set, drawn on the iPad
    PointerState = 5,   // compositor to node: the pointer locked, confined or moved by the compositor
    TextInputState = 6, // compositor to node: the app's text field, so the iPad raises its keyboard
    Connect = 7,        // app to node, on a hook channel only: one end of the process's own display connection
    Key = 16,           // node to compositor, from M7: a key by Linux evdev code
    PointerMotion = 17,
    PointerButton = 18,
    PointerRelative = 19,
    PointerAxis = 20,
    Touch = 21,
    Pen = 22,
    Text = 23,
    Keymap = 24,
};

struct Header {
    Kind kind;
    uint32_t size;
};

// The app's output after a commit: its buffer, one fd per plane, valid until FrameDone with the same sequence.
struct Frame {
    Header header{Kind::Frame, sizeof(Frame)};
    uint64_t sequence = 0;
    uint32_t width = 0, height = 0;
    uint32_t format = 0;  // DRM fourcc
    uint32_t planes = 0;
    uint64_t modifier = 0; // DRM format modifier; linear for shared memory
    uint32_t offsets[kMaxPlanes] = {};
    uint32_t strides[kMaxPlanes] = {};
    uint32_t shared_memory = 0; // 1: the fds are shared memory, 0: dmabufs
    int32_t damage_x = 0, damage_y = 0, damage_width = 0, damage_height = 0;
};

struct FrameDone {
    Header header{Kind::FrameDone, sizeof(FrameDone)};
    uint64_t sequence = 0;
};

struct Resize {
    Header header{Kind::Resize, sizeof(Resize)};
    uint32_t width = 0, height = 0;
    double rate = 60; // frames a second
};

enum class CursorKind : uint32_t { Hidden = 0, Named = 1, Image = 2 };

// The pointer's cursor as the app set it. Image: one shared-memory fd of kCursorFormat pixels.
struct Cursor {
    Header header{Kind::Cursor, sizeof(Cursor)};
    CursorKind kind = CursorKind::Hidden;
    uint32_t shape = 0; // Named: a wp_cursor_shape_device_v1 shape
    uint32_t width = 0, height = 0, stride = 0; // Image, in buffer pixels
    uint32_t scale = 1;                         // buffer pixels per output pixel
    int32_t hotspot_x = 0, hotspot_y = 0;       // Image, in buffer pixels
};

enum class Constraint : uint32_t { None = 0, Locked = 1, Confined = 2 };

// The iPad owns the pointer position; this reports a lock or confinement, and any move the compositor made itself.
struct PointerState {
    Header header{Kind::PointerState, sizeof(PointerState)};
    Constraint constraint = Constraint::None; // Locked: the iPad sends PointerRelative only
    double x = 0, y = 0;                      // output pixels
};

// The focused app's text-input-v3 field: while enabled the iPad shows its keyboard near the caret.
struct TextInputState {
    Header header{Kind::TextInputState, sizeof(TextInputState)};
    uint32_t enabled = 0;
    uint32_t hint = 0;    // zwp_text_input_v3 content_hint bits
    uint32_t purpose = 0; // zwp_text_input_v3 content_purpose
    int32_t caret_x = 0, caret_y = 0, caret_width = 0, caret_height = 0; // output pixels
};

struct Key {
    Header header{Kind::Key, sizeof(Key)};
    uint32_t time_ms = 0;
    uint32_t code = 0;
    uint32_t pressed = 0;
};

// Output coordinates in pixels.
struct PointerMotion {
    Header header{Kind::PointerMotion, sizeof(PointerMotion)};
    uint32_t time_ms = 0;
    double x = 0, y = 0;
};

struct PointerButton {
    Header header{Kind::PointerButton, sizeof(PointerButton)};
    uint32_t time_ms = 0;
    uint32_t button = 0; // Linux evdev code, such as BTN_LEFT
    uint32_t pressed = 0;
};

// Raw mouse motion: what a locked pointer receives. It never moves the pointer; PointerMotion does.
struct PointerRelative {
    Header header{Kind::PointerRelative, sizeof(PointerRelative)};
    uint64_t time_us = 0;
    double dx = 0, dy = 0;         // accelerated
    double dx_raw = 0, dy_raw = 0; // unaccelerated
};

enum class AxisSource : uint32_t { Wheel = 0, Finger = 1, Continuous = 2 }; // wl_pointer.axis_source

// Scrolling on both axes in one pointer frame; a finger scroll ends with a message of zero distance.
struct PointerAxis {
    Header header{Kind::PointerAxis, sizeof(PointerAxis)};
    uint32_t time_ms = 0;
    AxisSource source = AxisSource::Wheel;
    double dx = 0, dy = 0;                  // output pixels
    int32_t steps120_x = 0, steps120_y = 0; // wheel detents in 120ths; 0 for finger scrolling
};

enum class TouchPhase : uint32_t { Down = 0, Move = 1, Up = 2, Cancel = 3 };
// What a contact is to the app; Either: a touch when it listens for touch, else its mouse.
enum class TouchAs : uint32_t { Either = 0, Touch = 1, Mouse = 2 };

// One contact, whose first message says what it is; contacts of the same instant set more on all but the last.
struct Touch {
    Header header{Kind::Touch, sizeof(Touch)};
    uint32_t time_ms = 0;
    int32_t id = 0;
    TouchPhase phase = TouchPhase::Down;
    uint32_t more = 0;
    double x = 0, y = 0; // output pixels
    TouchAs as = TouchAs::Either;
};

enum PenFlag : uint32_t { kPenNear = 1, kPenDown = 2, kPenEraser = 4 };
enum PenButton : uint32_t { kPenBarrel = 1, kPenBarrel2 = 2 }; // BTN_STYLUS, BTN_STYLUS2

// The Pencil's whole state as a tablet-v2 pen; the compositor sends apps what changed.
struct Pen {
    Header header{Kind::Pen, sizeof(Pen)};
    uint32_t time_ms = 0;
    uint32_t flags = 0;   // PenFlag: near (hovering or touching), down (touching), eraser (the eraser tool)
    uint32_t buttons = 0; // PenButton bits
    double x = 0, y = 0;  // output pixels
    double pressure = 0;  // 0..1, after the node's pressure curve
    double distance = 0;  // 0..1 while hovering
    double tilt_x = 0, tilt_y = 0; // degrees, from pen_tilt
    double rotation = 0;           // degrees, the barrel roll
};

// Text from the iPad keyboard, applied together; this header, then commit and preedit UTF-8 (see text_message).
struct Text {
    Header header{Kind::Text, sizeof(Text)};
    uint32_t delete_before = 0, delete_after = 0; // UTF-8 bytes around the caret
    uint32_t commit_bytes = 0, preedit_bytes = 0;
    int32_t preedit_cursor_begin = -1, preedit_cursor_end = -1; // bytes into the preedit; -1 hides its cursor
};

// The iPad keyboard's layout as XKB names, so hardware key codes mean what the keycaps say.
struct Keymap {
    Header header{Kind::Keymap, sizeof(Keymap)};
    char layout[kKeymapNameMax] = {};
    char variant[kKeymapNameMax] = {};
    char options[kKeymapNameMax] = {};
};

// The largest packet either end sends.
constexpr size_t kMaxMessage = sizeof(Text) + 2 * kMaxTextBytes;

struct TextEdit {
    std::string commit;
    std::string preedit;
    int32_t preedit_cursor_begin = -1, preedit_cursor_end = -1;
    uint32_t delete_before = 0, delete_after = 0;
};

// One Text packet, or nullopt when a string is longer than kMaxTextBytes.
std::optional<std::vector<char>> text_message(const TextEdit& edit);
// A Text packet's edit, checked: sizes, valid UTF-8, cursor offsets inside the preedit.
std::optional<TextEdit> parse_text(const char* packet, size_t size);
// The code points of well-formed UTF-8 without zero bytes; nullopt for anything else.
std::optional<std::u32string> decode_utf8(const std::string& text);

// The Pencil's altitude and azimuth (UIKit radians) as tablet-v2 tilt degrees, as Moonlight's iPad client and Sunshine map them.
struct PenTilt {
    double x = 0, y = 0;
};
PenTilt pen_tilt(double altitude, double azimuth);
// The Pencil Pro's barrel roll, in radians, as tablet-v2 rotation: degrees in [0, 360).
double pen_rotation(double roll);

// A frame the node read, with its fds; the compositor runs the app's code, so nothing in it is trusted unchecked.
struct ReceivedFrame {
    Frame frame;
    std::vector<Fd> fds;
};

// A cursor, with its image for CursorKind::Image.
struct ReceivedCursor {
    Cursor cursor;
    Fd image;
};

using Message = std::variant<ReceivedFrame, ReceivedCursor, PointerState, TextInputState>;

// Reads one waiting message from the compositor and checks it. Nothing waiting: nullopt and no error.
std::optional<Message> receive(int channel, std::string* error = nullptr);

} // namespace dv::process::display
