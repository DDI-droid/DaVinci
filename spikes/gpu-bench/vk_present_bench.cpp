// #3: headless present loop (VK_EXT_headless_surface) to time vkQueuePresentKHR with and without the capture layer.
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define VKCK(x) do { VkResult v_ = (x); if (v_ != VK_SUCCESS) { std::printf("FAIL %s -> %d\n", #x, (int)v_); std::exit(1); } } while (0)

static double nowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void pct(const char* name, std::vector<double> v) {
    std::sort(v.begin(), v.end());
    double s = 0; for (double x : v) s += x;
    auto q = [&](double p) { return v[std::min(v.size() - 1, (size_t)(p * (v.size() - 1) + 0.5))]; };
    std::printf(" | %s p50=%.4f p99=%.4f max=%.4f mean=%.4f", name, q(0.5), q(0.99), v.back(), s / v.size());
}

int main(int argc, char** argv) {
    std::string want = argc > 1 ? argv[1] : "GB10";
    int frames = argc > 2 ? std::atoi(argv[2]) : 10000;
    uint32_t w = 640, h = 360;

    const char* ie[] = {"VK_KHR_surface", "VK_EXT_headless_surface"};
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &ai; ic.enabledExtensionCount = 2; ic.ppEnabledExtensionNames = ie;
    VkInstance in;
    VKCK(vkCreateInstance(&ic, nullptr, &in));
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(in, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(in, &n, pds.data());
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    for (auto p : pds) { vkGetPhysicalDeviceProperties(p, &props); if (std::strstr(props.deviceName, want.c_str())) { pd = p; break; } }
    if (!pd) { std::printf("no device matching %s\n", want.c_str()); return 1; }

    VkHeadlessSurfaceCreateInfoEXT hs{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    auto mkSurf = (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(in, "vkCreateHeadlessSurfaceEXT");
    VkSurfaceKHR surf;
    VKCK(mkSurf(in, &hs, nullptr, &surf));
    VkBool32 sup = 0;
    VkResult rs = vkGetPhysicalDeviceSurfaceSupportKHR(pd, 0, surf, &sup);
    VkSurfaceCapabilitiesKHR caps{};
    VkResult rc = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
    uint32_t nf = 0;
    VkResult rf = vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, nullptr);
    std::printf("device=\"%s\" surfaceSupport(r=%d)=%u caps r=%d formats r=%d count=%u\n", props.deviceName, rs, sup, rc, rf, nf);

    float prio = 1.f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = 0; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    const char* de[] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qi; dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = de;
    VkDevice d;
    VKCK(vkCreateDevice(pd, &dci, nullptr, &d));
    VkQueue q;
    vkGetDeviceQueue(d, 0, 0, &q);

    std::vector<VkSurfaceFormatKHR> fmts(std::max(nf, 1u), VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR});
    if (nf) vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, fmts.data());
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surf; sci.minImageCount = std::max(3u, caps.minImageCount);
    sci.imageFormat = fmts[0].format; sci.imageColorSpace = fmts[0].colorSpace;
    sci.imageExtent = {w, h}; sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR; sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR; sci.clipped = VK_TRUE;
    VkSwapchainKHR sc;
    VkResult rsc = vkCreateSwapchainKHR(d, &sci, nullptr, &sc);
    if (rsc != VK_SUCCESS) {
        sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        VkResult r2 = vkCreateSwapchainKHR(d, &sci, nullptr, &sc);
        std::printf("swapchain IMMEDIATE r=%d FIFO r=%d\n", rsc, r2);
        if (r2 != VK_SUCCESS) { std::printf("NO_PRESENT_PATH\n"); return 0; }
    }
    uint32_t ni = 0;
    vkGetSwapchainImagesKHR(d, sc, &ni, nullptr);
    std::vector<VkImage> imgs(ni);
    vkGetSwapchainImagesKHR(d, sc, &ni, imgs.data());

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool;
    VKCK(vkCreateCommandPool(d, &cpci, nullptr, &pool));
    std::vector<VkCommandBuffer> cbs(ni);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = ni;
    VKCK(vkAllocateCommandBuffers(d, &cbai, cbs.data()));
    // Fixed workload per frame: transition, full-image clear, transition to present.
    for (uint32_t i = 0; i < ni; ++i) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VKCK(vkBeginCommandBuffer(cbs[i], &bi));
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.image = imgs[i];
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cbs[i], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkClearColorValue col{{0.2f, 0.4f, 0.6f, 1.f}};
        vkCmdClearColorImage(cbs[i], imgs[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &col, 1, &b.subresourceRange);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = 0;
        vkCmdPipelineBarrier(cbs[i], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VKCK(vkEndCommandBuffer(cbs[i]));
    }
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    std::vector<VkSemaphore> acq(ni), done(ni);
    for (uint32_t i = 0; i < ni; ++i) { vkCreateSemaphore(d, &semi, nullptr, &acq[i]); vkCreateSemaphore(d, &semi, nullptr, &done[i]); }
    VkFence fence;
    vkCreateFence(d, &fci, nullptr, &fence);

    std::vector<double> frame, present;
    int warm = 200;
    double last = nowMs();
    for (int f = 0; f < warm + frames; ++f) {
        uint32_t idx;
        VkSemaphore a = acq[f % ni];
        VKCK(vkAcquireNextImageKHR(d, sc, UINT64_MAX, a, VK_NULL_HANDLE, &idx));
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &a; si.pWaitDstStageMask = &ws;
        si.commandBufferCount = 1; si.pCommandBuffers = &cbs[idx];
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &done[idx];
        VKCK(vkQueueSubmit(q, 1, &si, fence));
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &done[idx];
        pi.swapchainCount = 1; pi.pSwapchains = &sc; pi.pImageIndices = &idx;
        double p0 = nowMs();
        VKCK(vkQueuePresentKHR(q, &pi));
        double p1 = nowMs();
        vkWaitForFences(d, 1, &fence, VK_TRUE, UINT64_MAX);
        vkResetFences(d, 1, &fence);
        double t = nowMs();
        if (f >= warm) { frame.push_back(t - last); present.push_back(p1 - p0); }
        last = t;
    }
    vkDeviceWaitIdle(d);
    const char* layers = std::getenv("VK_INSTANCE_LAYERS");
    std::printf("RESULT present device=\"%s\" %ux%u frames=%d layer=%s sock=%s", props.deviceName, w, h, frames, layers ? layers : "none",
                std::getenv("DAVINCI_HOOK_SOCK") ? "yes" : "no");
    pct("frame_ms", frame);
    pct("present_call_ms", present);
    std::printf("\n");
    return 0;
}
