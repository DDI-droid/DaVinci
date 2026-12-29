#pragma once
#include <string>

// DaVinci's Vulkan hook takes each picture that a program presents, for RenderOn{VulkanHook}. The manifest of its layer, VkLayer_davinci_hook.json, is beside davinci-node.
namespace dv::process {

struct LaunchSpec;

namespace hook {

constexpr const char* kLayerName = "VK_LAYER_DAVINCI_hook";
constexpr const char* kChannelName = "vulkan-hook";
constexpr const char* kChannelEnv = "DAVINCI_VULKAN_HOOK_FD";

// Adds the layer, by the path of its manifest, and the shared channel to a launch spec.
void add(LaunchSpec& spec, const std::string& manifest);

} // namespace hook

} // namespace dv::process
