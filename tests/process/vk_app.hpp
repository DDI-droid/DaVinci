#pragma once
// A Vulkan app for the hook tests: presents frames of one colour to the surface it is given, then closes in order.
#include <volk.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

namespace dv::process::test {

constexpr uint32_t kWantedImages = 3;
constexpr float kChannelMax = 255.0f;
constexpr int kByteBits = 8;
constexpr unsigned long kChannelMask = 0xFF;
constexpr VkImageSubresourceRange kColor{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

[[noreturn]] inline void vk_fail(const char* what, VkResult result = VK_SUCCESS) {
    std::fprintf(stderr, "vulkan app: %s (%d)\n", what, int(result));
    std::exit(1);
}

inline void vk_check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) vk_fail(what, result);
}

inline VkClearColorValue colour_of(const char* hex) {
    unsigned long v = std::strtoul(hex, nullptr, 16);
    VkClearColorValue c{};
    for (int i = 0; i < 3; ++i) c.float32[i] = float((v >> (kByteBits * (2 - i))) & kChannelMask) / kChannelMax;
    c.float32[3] = 1.0f;
    return c;
}

// A kind of surface: the instance extension it needs besides VK_KHR_surface, and how to make one.
struct SurfaceKind {
    const char* extension;
    std::function<VkSurfaceKHR(VkInstance)> make;
};

struct VkApp {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> images;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence drawn_fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
    std::vector<VkSemaphore> drawn;

    void open(const SurfaceKind& kind, VkExtent2D extent) {
        vk_check(volkInitialize(), "loading Vulkan");
        const char* extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, kind.extension};
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = &app;
        info.enabledExtensionCount = 2;
        info.ppEnabledExtensionNames = extensions;
        vk_check(vkCreateInstance(&info, nullptr, &instance), "vkCreateInstance");
        volkLoadInstance(instance);
        uint32_t count = 1;
        VkResult listed = vkEnumeratePhysicalDevices(instance, &count, &physical);
        if ((listed != VK_SUCCESS && listed != VK_INCOMPLETE) || count == 0) vk_fail("no Vulkan device", listed);
        surface = kind.make(instance);
        make_device();
        make_swapchain(extent);
        make_commands();
    }

    void make_device() {
        VkBool32 presents = VK_FALSE;
        vk_check(vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &presents), "surface support");
        if (!presents) vk_fail("the first queue family cannot present");
        float priority = 1.0f;
        VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;
        const char* extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queue_info;
        info.enabledExtensionCount = 1;
        info.ppEnabledExtensionNames = extensions;
        vk_check(vkCreateDevice(physical, &info, nullptr, &device), "vkCreateDevice");
        vkGetDeviceQueue(device, family, 0, &queue);
    }

    void make_swapchain(VkExtent2D extent) {
        VkSurfaceCapabilitiesKHR caps{};
        vk_check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "surface capabilities");
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data());
        bool bgra = std::any_of(formats.begin(), formats.end(), [](auto f) { return f.format == VK_FORMAT_B8G8R8A8_UNORM; });
        if (!bgra) vk_fail("the surface offers no B8G8R8A8_UNORM");
        uint32_t wanted = std::max(caps.minImageCount, kWantedImages);
        if (caps.maxImageCount) wanted = std::min(wanted, caps.maxImageCount);
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = surface;
        info.minImageCount = wanted;
        info.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        info.clipped = VK_TRUE;
        vk_check(vkCreateSwapchainKHR(device, &info, nullptr, &swapchain), "vkCreateSwapchainKHR");
        vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
        images.resize(count);
        vkGetSwapchainImagesKHR(device, swapchain, &count, images.data());
    }

    void make_commands() {
        VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool_info.queueFamilyIndex = family;
        vk_check(vkCreateCommandPool(device, &pool_info, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;
        vk_check(vkAllocateCommandBuffers(device, &alloc, &commands), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vk_check(vkCreateFence(device, &fence, nullptr, &drawn_fence), "vkCreateFence");
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vk_check(vkCreateSemaphore(device, &semaphore, nullptr, &acquired), "vkCreateSemaphore");
        drawn.resize(images.size());
        for (auto& s : drawn) vk_check(vkCreateSemaphore(device, &semaphore, nullptr, &s), "vkCreateSemaphore");
    }

    void present(const VkClearColorValue& colour) {
        uint32_t index = 0;
        vk_check(vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index), "acquire");
        VkImage image = images[index];
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vk_check(vkBeginCommandBuffer(commands, &begin), "begin");
        VkImageMemoryBarrier to_clear{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, kColor};
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &to_clear);
        vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &kColor);
        VkImageMemoryBarrier to_present{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, kColor};
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &to_present);
        vk_check(vkEndCommandBuffer(commands), "end");
        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &acquired;
        submit.pWaitDstStageMask = &wait_stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &drawn[index];
        vk_check(vkQueueSubmit(queue, 1, &submit, drawn_fence), "submit");
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &drawn[index];
        info.swapchainCount = 1;
        info.pSwapchains = &swapchain;
        info.pImageIndices = &index;
        vk_check(vkQueuePresentKHR(queue, &info), "present");
        vk_check(vkWaitForFences(device, 1, &drawn_fence, VK_TRUE, UINT64_MAX), "wait");
        vk_check(vkResetFences(device, 1, &drawn_fence), "reset");
    }

    // Everything goes, in order, so the layer's own teardown runs as in a real app.
    void close() {
        vkDeviceWaitIdle(device);
        for (VkSemaphore s : drawn) vkDestroySemaphore(device, s, nullptr);
        vkDestroySemaphore(device, acquired, nullptr);
        vkDestroyFence(device, drawn_fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroySwapchainKHR(device, swapchain, nullptr);
        vkDestroyDevice(device, nullptr);
        vkDestroySurfaceKHR(instance, surface, nullptr);
        vkDestroyInstance(instance, nullptr);
    }
};

} // namespace dv::process::test
