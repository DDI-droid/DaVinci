#pragma once
#include <cstdint>

// Messages between the node and an app's compositor on the "display" channel: packets, buffers as fds by SCM_RIGHTS.
namespace dv::process::display {

constexpr const char* kChannelName = "display";
constexpr const char* kChannelEnv = "DAVINCI_DISPLAY_FD";
constexpr uint32_t kMaxPlanes = 4;
// Frames the compositor keeps locked for the node at once; past it, it waits for FrameDone.
constexpr uint32_t kMaxFramesInFlight = 3;

enum class Kind : uint32_t {
    Frame = 1,       // compositor to node: the output's new contents (M8 surfaces read these)
    FrameDone = 2,   // node to compositor: the buffer of that frame may be reused
    Resize = 3,      // node to compositor: the output's new size (fullscreen on the iPad)
    Key = 16,        // node to compositor, from M7: a key by Linux evdev code
    PointerMotion = 17,
    PointerButton = 18,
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

} // namespace dv::process::display
