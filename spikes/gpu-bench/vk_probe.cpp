// Reports what NVIDIA's Vulkan driver exposes for headless present, Vulkan Video encode and CUDA interop.
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

static bool has(const std::set<std::string>& s, const char* n) { return s.count(n) > 0; }

int main() {
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> ie(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, ie.data());
    std::set<std::string> inst;
    for (auto& e : ie) inst.insert(e.extensionName);
    uint32_t apiv = 0;
    vkEnumerateInstanceVersion(&apiv);
    std::printf("loader api %u.%u.%u, %zu instance extensions\n", VK_API_VERSION_MAJOR(apiv), VK_API_VERSION_MINOR(apiv), VK_API_VERSION_PATCH(apiv), inst.size());
    for (const char* x : {"VK_EXT_headless_surface", "VK_KHR_surface", "VK_KHR_display", "VK_KHR_xcb_surface", "VK_KHR_xlib_surface", "VK_KHR_wayland_surface", "VK_EXT_direct_mode_display", "VK_EXT_acquire_drm_display"})
        std::printf("  instance %-28s %s\n", x, has(inst, x) ? "YES" : "no");

    std::vector<const char*> en;
    if (has(inst, "VK_EXT_headless_surface")) { en.push_back("VK_EXT_headless_surface"); en.push_back("VK_KHR_surface"); }
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &ai;
    ic.enabledExtensionCount = (uint32_t)en.size();
    ic.ppEnabledExtensionNames = en.data();
    VkInstance in;
    if (vkCreateInstance(&ic, nullptr, &in) != VK_SUCCESS) { std::printf("vkCreateInstance failed\n"); return 1; }

    vkEnumeratePhysicalDevices(in, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(in, &n, pds.data());
    for (auto pd : pds) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd, &p);
        uint32_t dv = p.driverVersion;
        std::printf("device %s api %u.%u.%u driver %u.%u.%u type %d\n", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
                    dv >> 22, (dv >> 14) & 0xff, (dv >> 6) & 0xff, (int)p.deviceType);
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> de(n);
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, de.data());
        std::set<std::string> dev;
        for (auto& e : de) dev.insert(e.extensionName);
        for (const char* x : {"VK_KHR_swapchain", "VK_KHR_video_queue", "VK_KHR_video_encode_queue", "VK_KHR_video_encode_h264", "VK_KHR_video_encode_h265", "VK_KHR_video_encode_av1",
                              "VK_KHR_video_maintenance1", "VK_KHR_video_decode_h264", "VK_KHR_external_memory_fd", "VK_KHR_external_semaphore_fd", "VK_EXT_external_memory_dma_buf"})
            std::printf("  device %-30s %s\n", x, has(dev, x) ? "YES" : "no");
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
        std::vector<VkQueueFamilyProperties> qf(n);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qf.data());
        for (uint32_t i = 0; i < n; ++i)
            std::printf("  queue family %u count %u flags 0x%x%s%s\n", i, qf[i].queueCount, qf[i].queueFlags,
                        (qf[i].queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) ? " VIDEO_ENCODE" : "", (qf[i].queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) ? " VIDEO_DECODE" : "");

        if (has(dev, "VK_KHR_video_encode_h264")) {
            auto getCaps = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)vkGetInstanceProcAddr(in, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
            VkVideoEncodeH264ProfileInfoKHR hp{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR};
            hp.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
            VkVideoProfileInfoKHR prof{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, &hp};
            prof.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
            prof.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
            prof.lumaBitDepth = prof.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
            VkVideoEncodeH264CapabilitiesKHR h264c{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
            VkVideoEncodeCapabilitiesKHR ec{VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR, &h264c};
            VkVideoCapabilitiesKHR vc{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &ec};
            VkResult r = getCaps(pd, &prof, &vc);
            std::printf("  h264 encode caps r=%d maxExtent %ux%u maxDpbSlots %u maxActiveRefs %u rcModes 0x%x maxBitrate %llu encodeCaps 0x%x\n", r,
                        vc.maxCodedExtent.width, vc.maxCodedExtent.height, vc.maxDpbSlots, vc.maxActiveReferencePictures, ec.rateControlModes,
                        (unsigned long long)ec.maxBitrate, ec.flags);
        }

        if (has(inst, "VK_EXT_headless_surface")) {
            VkHeadlessSurfaceCreateInfoEXT hs{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
            auto mk = (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(in, "vkCreateHeadlessSurfaceEXT");
            VkSurfaceKHR s;
            VkResult r = mk(in, &hs, nullptr, &s);
            std::printf("  headless surface create r=%d\n", r);
            if (r == VK_SUCCESS) {
                VkBool32 sup = 0;
                vkGetPhysicalDeviceSurfaceSupportKHR(pd, 0, s, &sup);
                VkSurfaceCapabilitiesKHR sc;
                r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, s, &sc);
                vkGetPhysicalDeviceSurfacePresentModesKHR(pd, s, &n, nullptr);
                std::vector<VkPresentModeKHR> pm(n);
                vkGetPhysicalDeviceSurfacePresentModesKHR(pd, s, &n, pm.data());
                std::printf("  headless: queue0 present support %u, caps r=%d images %u..%u, present modes:", sup, r, sc.minImageCount, sc.maxImageCount);
                for (auto m : pm) std::printf(" %d", (int)m);
                std::printf("\n");
                vkDestroySurfaceKHR(in, s, nullptr);
            }
        }
    }
    vkDestroyInstance(in, nullptr);
    return 0;
}
