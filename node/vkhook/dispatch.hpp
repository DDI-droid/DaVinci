#pragma once
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <cstring>

// What this layer calls further down the chain, per instance and per device.
namespace dv::vkhook {

// The loader's dispatch pointer, shared by an instance and its physical devices, and by a device and its queues.
using DispatchKey = void*;
inline DispatchKey key_of(const void* handle) {
    DispatchKey key;
    std::memcpy(&key, handle, sizeof(key));
    return key;
}

#define DV_INSTANCE_FUNCTIONS(X)                                                                                         \
    X(DestroyInstance)                                                                                                   \
    X(EnumerateDeviceExtensionProperties)                                                                                \
    X(GetPhysicalDeviceProperties)                                                                                       \
    X(GetPhysicalDeviceQueueFamilyProperties)                                                                            \
    X(GetPhysicalDeviceMemoryProperties)                                                                                 \
    X(GetPhysicalDeviceFormatProperties)                                                                                 \
    X(GetPhysicalDeviceFormatProperties2)                                                                                \
    X(GetPhysicalDeviceImageFormatProperties2)

#define DV_DEVICE_FUNCTIONS(X)                                                                                           \
    X(DestroyDevice)                                                                                                     \
    X(GetDeviceQueue)                                                                                                    \
    X(GetDeviceQueue2)                                                                                                   \
    X(CreateSwapchainKHR)                                                                                                \
    X(DestroySwapchainKHR)                                                                                               \
    X(GetSwapchainImagesKHR)                                                                                             \
    X(QueuePresentKHR)                                                                                                   \
    X(QueueSubmit)                                                                                                       \
    X(CreateImage)                                                                                                       \
    X(DestroyImage)                                                                                                      \
    X(GetImageMemoryRequirements)                                                                                        \
    X(GetImageSubresourceLayout)                                                                                         \
    X(AllocateMemory)                                                                                                    \
    X(FreeMemory)                                                                                                        \
    X(BindImageMemory)                                                                                                   \
    X(GetMemoryFdKHR)                                                                                                    \
    X(CreateCommandPool)                                                                                                 \
    X(DestroyCommandPool)                                                                                                \
    X(AllocateCommandBuffers)                                                                                            \
    X(FreeCommandBuffers)                                                                                                \
    X(BeginCommandBuffer)                                                                                                \
    X(EndCommandBuffer)                                                                                                  \
    X(CmdPipelineBarrier)                                                                                                \
    X(CmdCopyImage)                                                                                                      \
    X(CmdBlitImage)                                                                                                      \
    X(CreateFence)                                                                                                       \
    X(DestroyFence)                                                                                                      \
    X(WaitForFences)                                                                                                     \
    X(ResetFences)                                                                                                       \
    X(CreateSemaphore)                                                                                                   \
    X(DestroySemaphore)

#define DV_DECLARE(name) PFN_vk##name name = nullptr;

struct InstanceTable {
    VkInstance instance = VK_NULL_HANDLE;
    uint32_t api_version = VK_API_VERSION_1_0; // what the app asked for
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    DV_INSTANCE_FUNCTIONS(DV_DECLARE)

    void load(VkInstance i, PFN_vkGetInstanceProcAddr gipa);
};

struct DeviceTable {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
    PFN_vkSetDeviceLoaderData SetDeviceLoaderData = nullptr; // for the command buffers this layer allocates
    PFN_vkGetImageDrmFormatModifierPropertiesEXT GetImageDrmFormatModifierPropertiesEXT = nullptr; // when enabled
    DV_DEVICE_FUNCTIONS(DV_DECLARE)

    void load(VkDevice d, PFN_vkGetDeviceProcAddr gdpa);
    // Whether everything capture calls is there.
    bool complete() const;
};

#undef DV_DECLARE

} // namespace dv::vkhook
