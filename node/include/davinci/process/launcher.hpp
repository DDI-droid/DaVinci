#pragma once
#include "davinci/process/cgroup.hpp"

// What the supervisor and davinci-launch, the program that starts each tree, agree on.
namespace dv::process {

constexpr const char* kLauncherName = "davinci-launch";
constexpr int kLaunchFailedExit = 127;
// The app's LD_PRELOAD travels under this name, so preloaded libraries load in the app and not in davinci-launch.
constexpr const char* kPreloadVar = "LD_PRELOAD";
constexpr const char* kStashedPreloadVar = "DAVINCI_LAUNCH_LD_PRELOAD";
constexpr const char* kNamespaceError =
    "cannot give the tree its own namespaces (unprivileged user namespaces must be allowed, "
    "for example kernel.apparmor_restrict_unprivileged_userns=0 on Ubuntu)";

} // namespace dv::process
