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
constexpr const char* kNamespaceHint =
    "unprivileged user namespaces must be allowed, for example kernel.apparmor_restrict_unprivileged_userns=0 on Ubuntu";

} // namespace dv::process
