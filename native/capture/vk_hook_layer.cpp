// An explicit Vulkan layer: intercepts vkQueuePresentKHR in any app that enables it via
// VK_INSTANCE_LAYERS — no process injection, this is Vulkan's own supported extension point.
// Dispatch mechanics verified against LunarG/VulkanTools' own layersvt (screenshot.cpp,
// vk_layer_table.cpp): dispatch key = memcpy of the object's first pointer-sized bytes
// (the loader's own dispatch pointer, never read via a pointer-cast — that would break
// C++ aliasing rules), chain-walked to find VK_LAYER_LINK_INFO.

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

using DispatchKey = void*;

// Carries intercepted frames out of this process over a Unix socket, per
// docs/node-framework-design.md's hookstream wire format: 1 byte flags,
// 8 bytes timestamp_us, 4 bytes length, then the payload — all big-endian.
// Connects lazily, once, on the first present; a missing/unset
// DAVINCI_HOOK_SOCK just means no one's listening (e.g. running under
// headless_probe's sibling vkcube test) and frames are silently dropped.
class HookSocket {
public:
    static HookSocket& instance() {
        static HookSocket s;
        return s;
    }

    void sendFrame(bool keyframe, uint64_t timestampUs, const void* data, uint32_t len) {
        std::call_once(connectOnce_, [this] { connect(); });
        if (fd_ < 0) return;

        uint8_t header[1 + 8 + 4];
        header[0] = keyframe ? 1 : 0;
        for (int i = 0; i < 8; ++i) header[1 + i] = static_cast<uint8_t>(timestampUs >> (8 * (7 - i)));
        for (int i = 0; i < 4; ++i) header[9 + i] = static_cast<uint8_t>(len >> (8 * (3 - i)));

        if (writeAll(header, sizeof(header)) && writeAll(data, len)) return;
        // A write failure (e.g. the Go side stopped accepting) means this
        // connection is dead; don't keep retrying every frame.
        close(fd_);
        fd_ = -1;
    }

private:
    void connect() {
        const char* path = std::getenv("DAVINCI_HOOK_SOCK");
        if (!path || !*path) return;

        fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd_ < 0) return;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
        if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            close(fd_);
            fd_ = -1;
        }
    }

    bool writeAll(const void* data, size_t len) {
        auto* p = static_cast<const uint8_t*>(data);
        size_t sent = 0;
        while (sent < len) {
            ssize_t n = ::write(fd_, p + sent, len - sent);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    std::once_flag connectOnce_;
    int fd_ = -1;
};

DispatchKey dispatchKeyOf(const void* handle) {
    DispatchKey key;
    std::memcpy(&key, handle, sizeof(key));
    return key;
}

struct InstanceDispatch {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
    PFN_vkDestroyInstance DestroyInstance;
};

struct DeviceDispatch {
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkQueuePresentKHR QueuePresentKHR;
};

std::mutex g_mutex;
std::unordered_map<DispatchKey, InstanceDispatch> g_instanceDispatch;
std::unordered_map<DispatchKey, DeviceDispatch> g_deviceDispatch;

VkLayerInstanceCreateInfo* findInstanceLinkInfo(const VkInstanceCreateInfo* createInfo) {
    auto* node = reinterpret_cast<const VkLayerInstanceCreateInfo*>(createInfo->pNext);
    while (node) {
        if (node->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && node->function == VK_LAYER_LINK_INFO) {
            return const_cast<VkLayerInstanceCreateInfo*>(node);
        }
        node = reinterpret_cast<const VkLayerInstanceCreateInfo*>(node->pNext);
    }
    return nullptr;
}

VkLayerDeviceCreateInfo* findDeviceLinkInfo(const VkDeviceCreateInfo* createInfo) {
    auto* node = reinterpret_cast<const VkLayerDeviceCreateInfo*>(createInfo->pNext);
    while (node) {
        if (node->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && node->function == VK_LAYER_LINK_INFO) {
            return const_cast<VkLayerDeviceCreateInfo*>(node);
        }
        node = reinterpret_cast<const VkLayerDeviceCreateInfo*>(node->pNext);
    }
    return nullptr;
}

} // namespace

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL DaVinci_CreateInstance(const VkInstanceCreateInfo* createInfo,
                                                       const VkAllocationCallbacks* allocator,
                                                       VkInstance* instance) {
    VkLayerInstanceCreateInfo* linkInfo = findInstanceLinkInfo(createInfo);
    if (!linkInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = linkInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto createNext = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    linkInfo->u.pLayerInfo = linkInfo->u.pLayerInfo->pNext;

    VkResult result = createNext(createInfo, allocator, instance);
    if (result != VK_SUCCESS) return result;

    InstanceDispatch dispatch;
    dispatch.GetInstanceProcAddr = gipa;
    dispatch.DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(*instance, "vkDestroyInstance"));
    std::lock_guard<std::mutex> lock(g_mutex);
    g_instanceDispatch[dispatchKeyOf(*instance)] = dispatch;
    std::fprintf(stderr, "[davinci_capture] instance created, hook active\n");
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DaVinci_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* allocator) {
    DispatchKey key = dispatchKeyOf(instance);
    PFN_vkDestroyInstance destroyNext;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        destroyNext = g_instanceDispatch[key].DestroyInstance;
        g_instanceDispatch.erase(key);
    }
    destroyNext(instance, allocator);
}

// Resolves vkCreateDevice via the next GetInstanceProcAddr with a NULL instance — a
// simplification some stricter layers avoid by tracking physicalDevice->instance, but
// accepted practice for a layer this minimal (the loader's vkCreateDevice trampoline
// doesn't require a real instance to route correctly).
VKAPI_ATTR VkResult VKAPI_CALL DaVinci_CreateDevice(VkPhysicalDevice physicalDevice,
                                                     const VkDeviceCreateInfo* createInfo,
                                                     const VkAllocationCallbacks* allocator,
                                                     VkDevice* device) {
    VkLayerDeviceCreateInfo* linkInfo = findDeviceLinkInfo(createInfo);
    if (!linkInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = linkInfo->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = linkInfo->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    auto createNext = reinterpret_cast<PFN_vkCreateDevice>(gipa(nullptr, "vkCreateDevice"));
    linkInfo->u.pLayerInfo = linkInfo->u.pLayerInfo->pNext;

    VkResult result = createNext(physicalDevice, createInfo, allocator, device);
    if (result != VK_SUCCESS) return result;

    DeviceDispatch dispatch;
    dispatch.GetDeviceProcAddr = gdpa;
    dispatch.DestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(gdpa(*device, "vkDestroyDevice"));
    dispatch.QueuePresentKHR = reinterpret_cast<PFN_vkQueuePresentKHR>(gdpa(*device, "vkQueuePresentKHR"));
    std::lock_guard<std::mutex> lock(g_mutex);
    g_deviceDispatch[dispatchKeyOf(*device)] = dispatch;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DaVinci_DestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator) {
    DispatchKey key = dispatchKeyOf(device);
    PFN_vkDestroyDevice destroyNext;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        destroyNext = g_deviceDispatch[key].DestroyDevice;
        g_deviceDispatch.erase(key);
    }
    destroyNext(device, allocator);
}

// A VkQueue shares its VkDevice's dispatch key — the loader sets the same magic pointer
// for a device and everything created from it.
VKAPI_ATTR VkResult VKAPI_CALL DaVinci_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* presentInfo) {
    PFN_vkQueuePresentKHR presentNext = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_deviceDispatch.find(dispatchKeyOf(queue));
        if (it != g_deviceDispatch.end()) presentNext = it->second.QueuePresentKHR;
    }
    if (!presentNext) return VK_ERROR_DEVICE_LOST;

    static std::atomic<int> frameCount{0};
    int n = ++frameCount;
    if (n % 60 == 1) {
        std::fprintf(stderr, "[davinci_capture] intercepted present #%d, %u swapchain(s)\n",
                     n, presentInfo->swapchainCount);
    }

    // Placeholder payload until real Vulkan-CUDA interop + NVENC encoding
    // lands here (docs/node-framework-design.md §11's next step) — this
    // proves the IPC mechanism itself, not real video yet.
    std::string placeholder = "frame " + std::to_string(n);
    HookSocket::instance().sendFrame(/*keyframe=*/n == 1,
                                      static_cast<uint64_t>(n) * 16667, // pretend ~60fps timestamps
                                      placeholder.data(), static_cast<uint32_t>(placeholder.size()));

    return presentNext(queue, presentInfo);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DaVinci_GetDeviceProcAddr(VkDevice device, const char* name) {
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_GetDeviceProcAddr);
    if (!std::strcmp(name, "vkDestroyDevice")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_DestroyDevice);
    if (!std::strcmp(name, "vkQueuePresentKHR")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_QueuePresentKHR);
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_deviceDispatch.find(dispatchKeyOf(device));
    if (it == g_deviceDispatch.end()) return nullptr;
    return it->second.GetDeviceProcAddr(device, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DaVinci_GetInstanceProcAddr(VkInstance instance, const char* name) {
    if (!std::strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_GetInstanceProcAddr);
    if (!std::strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_CreateInstance);
    if (!std::strcmp(name, "vkDestroyInstance")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_DestroyInstance);
    if (!std::strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_CreateDevice);
    if (!std::strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(DaVinci_GetDeviceProcAddr);
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_instanceDispatch.find(dispatchKeyOf(instance));
    if (it == g_instanceDispatch.end()) return nullptr;
    return it->second.GetInstanceProcAddr(instance, name);
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* versionStruct) {
    if (versionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (versionStruct->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    versionStruct->loaderLayerInterfaceVersion = 2;
    versionStruct->pfnGetInstanceProcAddr = DaVinci_GetInstanceProcAddr;
    versionStruct->pfnGetDeviceProcAddr = DaVinci_GetDeviceProcAddr;
    versionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

} // extern "C"
