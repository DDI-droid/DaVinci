// A Vulkan app for the hook tests: presents frames of one colour through a headless surface, then exits 0.
// Arguments: frames, milliseconds between them, the colour as RRGGBB, and optionally the colour of a second process
// it starts in the same tree, as a launcher starts a game.
#include <spawn.h>
#include <sys/wait.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

extern char** environ;

namespace {

constexpr VkExtent2D kExtent{64, 48};
constexpr uint32_t kWantedImages = 3;
constexpr float kChannelMax = 255.0f;
constexpr int kByteBits = 8;
constexpr unsigned long kChannelMask = 0xFF;
constexpr VkImageSubresourceRange kColor{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

[[noreturn]] void fail(const char* what, VkResult result = VK_SUCCESS) {
    std::fprintf(stderr, "vk_present_probe: %s (%d)\n", what, int(result));
    std::exit(1);
}

void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) fail(what, result);
}

VkClearColorValue colour_of(const char* hex) {
    unsigned long v = std::strtoul(hex, nullptr, 16);
    VkClearColorValue c{};
    for (int i = 0; i < 3; ++i) c.float32[i] = float((v >> (kByteBits * (2 - i))) & kChannelMask) / kChannelMax;
    c.float32[3] = 1.0f;
    return c;
}

struct App {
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

    void open() {
        const char* extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = &app;
        info.enabledExtensionCount = 2;
        info.ppEnabledExtensionNames = extensions;
        check(vkCreateInstance(&info, nullptr, &instance), "vkCreateInstance");
        uint32_t count = 1;
        VkResult listed = vkEnumeratePhysicalDevices(instance, &count, &physical);
        if ((listed != VK_SUCCESS && listed != VK_INCOMPLETE) || count == 0) fail("no Vulkan device", listed);
        auto create_surface = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(
            vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT"));
        if (!create_surface) fail("no headless surface");
        VkHeadlessSurfaceCreateInfoEXT surface_info{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
        check(create_surface(instance, &surface_info, nullptr, &surface), "vkCreateHeadlessSurfaceEXT");
        make_device();
        make_swapchain();
        make_commands();
    }

    void make_device() {
        VkBool32 presents = VK_FALSE;
        check(vkGetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &presents), "surface support");
        if (!presents) fail("the first queue family cannot present");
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
        check(vkCreateDevice(physical, &info, nullptr, &device), "vkCreateDevice");
        vkGetDeviceQueue(device, family, 0, &queue);
    }

    void make_swapchain() {
        VkSurfaceCapabilitiesKHR caps{};
        check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "surface capabilities");
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats.data());
        bool bgra = std::any_of(formats.begin(), formats.end(), [](auto f) { return f.format == VK_FORMAT_B8G8R8A8_UNORM; });
        if (!bgra) fail("the surface offers no B8G8R8A8_UNORM");
        uint32_t images = std::max(caps.minImageCount, kWantedImages);
        if (caps.maxImageCount) images = std::min(images, caps.maxImageCount);
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = surface;
        info.minImageCount = images;
        info.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = kExtent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        info.clipped = VK_TRUE;
        check(vkCreateSwapchainKHR(device, &info, nullptr, &swapchain), "vkCreateSwapchainKHR");
        vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
        this->images.resize(count);
        vkGetSwapchainImagesKHR(device, swapchain, &count, this->images.data());
    }

    void make_commands() {
        VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool_info.queueFamilyIndex = family;
        check(vkCreateCommandPool(device, &pool_info, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device, &alloc, &commands), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        check(vkCreateFence(device, &fence, nullptr, &drawn_fence), "vkCreateFence");
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        check(vkCreateSemaphore(device, &semaphore, nullptr, &acquired), "vkCreateSemaphore");
        drawn.resize(images.size());
        for (auto& s : drawn) check(vkCreateSemaphore(device, &semaphore, nullptr, &s), "vkCreateSemaphore");
    }

    void present(const VkClearColorValue& colour) {
        uint32_t index = 0;
        check(vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index), "acquire");
        VkImage image = images[index];
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        check(vkBeginCommandBuffer(commands, &begin), "begin");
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
        check(vkEndCommandBuffer(commands), "end");
        VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &acquired;
        submit.pWaitDstStageMask = &wait_stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &drawn[index];
        check(vkQueueSubmit(queue, 1, &submit, drawn_fence), "submit");
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &drawn[index];
        info.swapchainCount = 1;
        info.pSwapchains = &swapchain;
        info.pImageIndices = &index;
        check(vkQueuePresentKHR(queue, &info), "present");
        check(vkWaitForFences(device, 1, &drawn_fence, VK_TRUE, UINT64_MAX), "wait");
        check(vkResetFences(device, 1, &drawn_fence), "reset");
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

pid_t start_second(char* self, char* frames, char* interval, char* colour) {
    char* argv[] = {self, frames, interval, colour, nullptr};
    pid_t pid = 0;
    if (posix_spawn(&pid, self, nullptr, nullptr, argv, environ) != 0) fail("cannot start the second process");
    return pid;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4 && argc != 5) fail("usage: vk_present_probe frames interval_ms RRGGBB [RRGGBB]");
    int frames = std::atoi(argv[1]);
    auto interval = std::chrono::milliseconds(std::atoi(argv[2]));
    pid_t second = argc == 5 ? start_second(argv[0], argv[1], argv[2], argv[4]) : 0;
    App app;
    app.open();
    VkClearColorValue colour = colour_of(argv[3]);
    for (int i = 0; i < frames; ++i) {
        app.present(colour);
        std::this_thread::sleep_for(interval);
    }
    app.close();
    int status = 0;
    if (second && (::waitpid(second, &status, 0) != second || !WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
        fail("the second process failed");
    }
    return 0;
}
