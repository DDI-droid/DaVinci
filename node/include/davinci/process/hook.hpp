#pragma once
#include <optional>
#include <string>

#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"
#include "davinci/process/launch.hpp"

// The Vulkan hook layer, built from a preloaded layer and one channel. Every process in the tree that presents with
// Vulkan opens its own display connection by passing one end of a new socket pair over that shared channel, and sends
// its captured images there as display::Frame; the node returns each with display::FrameDone on the same connection.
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

// Takes one waiting Connect from the shared channel: a process's own connection, checked and non-blocking.
// Nothing waiting: nullopt and no error.
std::optional<Fd> accept(int channel, std::string* error = nullptr);

} // namespace dv::process::hook
