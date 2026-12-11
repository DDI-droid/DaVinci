#pragma once
#include "davinci/process/cgroup.hpp"

// What the supervisor and davinci-launch, the program that starts each tree, agree on.
namespace dv::process {

constexpr const char* kLauncherName = "davinci-launch";
constexpr int kLaunchFailedExit = 127;
// The app's loader variables (LD_*) travel under this prefix, so they act in the app and never in davinci-launch.
constexpr const char* kLauncherPrefix = "DAVINCI_LAUNCH_";
constexpr const char* kLoaderPrefix = "LD_";
constexpr const char* kPreloadVar = "LD_PRELOAD";
constexpr const char* kRuntimeDirVar = "XDG_RUNTIME_DIR";
constexpr const char* kSessionBusVar = "DBUS_SESSION_BUS_ADDRESS";
// Where X servers put their path sockets; each tree gets its own.
constexpr const char* kX11SocketDir = "/tmp/.X11-unix";
// The tree's own devices, one "CLASS PATH" per line with the host's path. davinci-launch gives the tree a /dev of its
// own holding these, the basic devices and the host's GPUs.
constexpr const char* kDevicesVar = "DAVINCI_LAUNCH_DEVICES";
constexpr const char* kInputDir = "/dev/input";
constexpr const char* kUdevDir = "/run/udev";
// Device classes: input nodes by what udev would call them, raw HID nodes, and host devices the launch spec names.
constexpr const char* kJoystickClass = "joystick";
constexpr const char* kAccelerometerClass = "accelerometer";
constexpr const char* kTouchpadClass = "touchpad";
constexpr const char* kOtherInputClass = "input";
constexpr const char* kRawClass = "raw";
constexpr const char* kHostClass = "host";
// The udev database lines for each input class, which libudev and SDL read, as Wolf writes them.
constexpr const char* kJoystickUdevEntry = "E:ID_INPUT=1\nE:ID_INPUT_JOYSTICK=1\nE:ID_BUS=usb\nG:seat\nG:uaccess\nQ:seat\nQ:uaccess\nV:1\n";
constexpr const char* kAccelerometerUdevEntry =
    "E:ID_INPUT=1\nE:ID_INPUT_ACCELEROMETER=1\nE:ID_BUS=usb\nG:seat\nG:uaccess\nQ:seat\nQ:uaccess\nV:1\n";
constexpr const char* kOtherInputUdevEntry = "E:ID_INPUT=1\nE:ID_BUS=usb\nG:seat\nG:uaccess\nQ:seat\nQ:uaccess\nV:1\n";
constexpr const char* kTouchpadUdevEntry = "E:ID_INPUT=1\nE:ID_INPUT_TOUCHPAD=1\nE:ID_BUS=usb\nG:seat\nG:uaccess\nQ:seat\nQ:uaccess\nV:1\n";
constexpr const char* kNamespaceHint =
    "unprivileged user namespaces must be allowed, for example kernel.apparmor_restrict_unprivileged_userns=0 on Ubuntu";

} // namespace dv::process
