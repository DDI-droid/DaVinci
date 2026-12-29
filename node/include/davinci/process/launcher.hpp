#pragma once
#include "davinci/process/cgroup.hpp"

// What the supervisor and davinci-launch, the program that starts each tree, agree on.
namespace dv::process {

constexpr const char* kLauncherName = "davinci-launch";
constexpr const char* kCompositorName = "davinci-compositor";
// With a compositor between them, one davinci-launch isolates the tree and a second runs the app inside.
constexpr const char* kIsolateMode = "--isolate";
constexpr const char* kRunMode = "--run";
// What the second one reports before anything else: the app's display is up.
constexpr const char* kDisplayUp = "\n";
constexpr int kLaunchFailedExit = 127;
// The app's loader variables (LD_*) travel under this prefix, so they act in the app and never in davinci-launch.
constexpr const char* kLauncherPrefix = "DAVINCI_LAUNCH_";
constexpr const char* kLoaderPrefix = "LD_";
constexpr const char* kPreloadVar = "LD_PRELOAD";
constexpr const char* kRuntimeDirVar = "XDG_RUNTIME_DIR";
constexpr const char* kSessionBusVar = "DBUS_SESSION_BUS_ADDRESS";
// Where X servers put their path sockets; each tree gets its own.
constexpr const char* kX11SocketDir = "/tmp/.X11-unix";
// The tree's own input devices: their nodes, one host path per line; davinci-launch shows the tree only these.
constexpr const char* kDevicesVar = "DAVINCI_LAUNCH_DEVICES";
constexpr const char* kInputDir = "/dev/input";
constexpr const char* kUdevDir = "/run/udev";
constexpr const char* kInputDeviceHelperMode = "--input-device";
constexpr int kInputDeviceHelperPidfd = 3;
constexpr int kInputDeviceHelperReport = 4;
constexpr int kInputDeviceHelperArgs = 5;
// The udev database lines that make libudev, and SDL through it, list a node as a joystick, as Wolf writes them.
constexpr const char* kJoystickUdevEntry = "E:ID_INPUT=1\nE:ID_INPUT_JOYSTICK=1\nE:ID_BUS=usb\nG:seat\nG:uaccess\nQ:seat\nQ:uaccess\nV:1\n";
constexpr const char* kHidrawUdevEntry = "E:ID_BUS=usb\nV:1\n";
constexpr const char* kNamespaceHint =
    "unprivileged user namespaces must be allowed, for example kernel.apparmor_restrict_unprivileged_userns=0 on Ubuntu";

} // namespace dv::process
