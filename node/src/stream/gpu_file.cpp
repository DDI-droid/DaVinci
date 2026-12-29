#include "gpu_file.hpp"

#include <unistd.h>
#include <volk.h>

#include <algorithm>
#include <vector>

#include "render/vulkan_device.hpp"

namespace dv::stream {

namespace {

std::vector<VkPhysicalDevice> gpus_of(VkInstance instance) {
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> gpus(count);
    vkEnumeratePhysicalDevices(instance, &count, gpus.data());
    gpus.resize(count);
    return gpus;
}

} // namespace

std::string gpu_file() {
    const auto ours = render::VulkanDevice::open({}, nullptr);
    if (!ours) return {};
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS) return {};
    std::string file;
    for (const VkPhysicalDevice gpu : gpus_of(instance)) {
        VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, &drm};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vkGetPhysicalDeviceProperties2(gpu, &properties);
        if (drm.hasRender && std::ranges::equal(id.deviceUUID, ours->uuid())) file = "/dev/dri/renderD" + std::to_string(drm.renderMinor);
    }
    vkDestroyInstance(instance, nullptr);
    return ::access(file.c_str(), R_OK | W_OK) == 0 ? file : std::string();
}

} // namespace dv::stream
