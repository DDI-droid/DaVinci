#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/world.hpp"

// A program as an entity: code writes what it wants of the program, and the machine it runs on writes what it is doing.
namespace dv::process {

// Caps on a process tree; zero leaves a resource unlimited.
struct Limits {
    uint64_t memory_max = 0;  // bytes; a capped tree gets no swap, and past the cap the OOM killer acts inside it
    uint64_t memory_high = 0; // bytes; past it the tree is throttled, never killed
    double cpus = 0;          // CPU time as a number of whole CPUs, such as 1.5
    uint32_t cpu_weight = 0;  // share against the other trees, 1 to 10000
    uint32_t pids_max = 0;
    bool operator==(const Limits&) const = default;
};

enum class ChannelKind : uint8_t { Stream, Packets };

// An extra socket handed to the app. The app reads its fd number from `env`; the node finds its end by `name`.
struct Channel {
    std::string name;
    std::string env;
    ChannelKind kind = ChannelKind::Packets;
    bool operator==(const Channel&) const = default;
};

enum class PreloadKind : uint8_t { Library, VulkanLayer };

// Loaded into the app before it starts: a shared library, or a Vulkan layer by manifest path and layer name.
struct Preload {
    PreloadKind kind = PreloadKind::Library;
    std::string path;
    std::string layer;
    bool operator==(const Preload&) const = default;
};

// How large the display is that a program shows its windows on, in pixels; zero for a program without one.
struct DisplaySize {
    uint32_t width = 0;
    uint32_t height = 0;
    bool operator==(const DisplaySize&) const = default;
};

// How to launch a program.
struct LaunchSpec {
    std::vector<std::string> argv;  // argv[0] is looked up in the app's own PATH
    std::vector<std::string> env;   // "NAME=value" sets and "NAME" unsets, over the node's environment
    std::string cwd;                // empty: the node's
    std::string log;                // stdout and stderr appended here; empty: the node's
    std::vector<Preload> preload;
    std::vector<Channel> channels;
    Limits limits;
    DisplaySize display;            // a size gives the program a compositor of its own; without one it starts directly
    bool outlives_main = false;     // the tree keeps running after its main process exits
    uint32_t stop_grace_ms = 10000; // from SIGTERM to SIGKILL when the tree is stopped
    bool operator==(const LaunchSpec&) const = default;
};

// Keeps a launch spec as a payload, for DaVinciProcess::launch.
Hash128 store(World& w, const LaunchSpec& spec);
// The launch spec in a payload's bytes; none when they hold something else.
std::optional<LaunchSpec> launch_spec(std::span<const std::byte> payload);

enum class Wanted : uint8_t { Stopped, Running, Paused };

// What code wants of the program. DaVinci writes Stopped here when a board loads and when the program ends by itself.
struct DaVinciProcess {
    Hash128 launch;
    Wanted wanted = Wanted::Stopped;
    uint8_t pad[7] = {};
    bool operator==(const DaVinciProcess&) const = default;
};

enum class Doing : uint8_t { Running, Paused, Ended };

constexpr size_t kWhyBytes = 256;

// What the program is doing, or its exit code, the signal that ended it, or why it doesn't run. Only the machine it runs on writes this.
struct ProcessState {
    Doing doing = Doing::Ended;
    uint8_t pad[3] = {};
    int32_t exit_code = 0;
    int32_t signal = 0;
    char why[kWhyBytes] = {};
};

enum class TouchAs : uint8_t { Touch, Mouse, Trackpad };

// On the entity that shows a program's window: what its fingers are there. Without it they are touches for a program that listens for touch, and its mouse otherwise.
struct TouchMode {
    TouchAs as = TouchAs::Touch;
    uint8_t pad[3] = {};
    // On a trackpad: how far the cursor goes for each point that the finger goes.
    float speed = 1;
    bool operator==(const TouchMode&) const = default;
};

// Whether an iPad's touch takes a program over while the one in control holds nothing down, only the iPad that code names is heard, or all are.
enum class Control : uint8_t { TakeOver, Exclusive, Merge };

// On a program: the iPad whose fingers and Pencil it hears. Code writes it, and under TakeOver, as without it, the main node does. On the entities that show its window the main node says the same.
struct ControlledBy {
    Id iPad;
    Control how = Control::TakeOver;
    uint8_t pad[7] = {};
    bool operator==(const ControlledBy&) const = default;
};

// The only iPad that the program, or the one this entity shows, hears; null while every one is heard.
inline Id in_control(World& w, Id on) {
    const ControlledBy* by = w.get<ControlledBy>(on);
    return by && by->how != Control::Merge ? by->iPad : Id{};
}

// On the entity that shows a program's window as a trackpad: the cursor that the program set, and where it put it by itself, in the entity's own units. The main node writes it.
struct WindowCursor {
    // Nothing while the program shows none.
    Hash128 picture;
    uint32_t width = 0, height = 0;
    // How large one of its pixels is.
    Vec2 pixel;
    // From its corner to the point that is where the cursor is.
    Vec2 hot_spot;
    // Where the program last moved it, and how often it has.
    Vec2 moved_to;
    uint32_t moves = 0;
    // 1 while the program holds the pointer where it is and only hears how far it is moved.
    uint32_t locked = 0;
};

void register_types(World& w);

} // namespace dv::process

DV_FIELDS(dv::process::DaVinciProcess, launch, wanted, pad)
DV_DELIVERY(dv::process::DaVinciProcess, ::dv::Delivery::Pushed, launch)
DV_SPARSE(dv::process::DaVinciProcess)
DV_FIELDS(dv::process::ProcessState, doing, pad, exit_code, signal, why)
DV_SPARSE(dv::process::ProcessState)
DV_FIELDS(dv::process::TouchMode, as, pad, speed)
DV_SPARSE(dv::process::TouchMode)
DV_FIELDS(dv::process::ControlledBy, iPad, how, pad)
DV_SPARSE(dv::process::ControlledBy)
DV_FIELDS(dv::process::WindowCursor, picture, width, height, pixel, hot_spot, moved_to, moves, locked)
DV_DELIVERY(dv::process::WindowCursor, ::dv::Delivery::Pushed, picture)
DV_SPARSE(dv::process::WindowCursor)
