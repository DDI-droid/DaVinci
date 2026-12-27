#pragma once
#include <optional>
#include <string>

#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"

namespace dv::process {
struct LaunchSpec;
}

// The Vulkan hook: each presenting process opens its own connection over the shared channel and sends Frames.
namespace dv::process::hook {

constexpr const char* kLayerName = "VK_LAYER_DAVINCI_hook";
constexpr const char* kChannelName = "vulkan-hook";
constexpr const char* kChannelEnv = "DAVINCI_VULKAN_HOOK_FD";

// App to node, on the shared channel only, with the process's end of its connection by SCM_RIGHTS.
struct Connect {
    display::Header header{display::Kind::Connect, sizeof(Connect)};
};

// Adds the layer, by the path of its manifest, and the shared channel to a launch spec.
void add(LaunchSpec& spec, const std::string& manifest);

// Takes one waiting Connect from the shared channel, checked and non-blocking; nullopt when none.
std::optional<Fd> accept(int channel, std::string* error = nullptr);

} // namespace dv::process::hook
