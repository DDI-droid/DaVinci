// DaVinci's Vulkan hook layer: captures each presented image for the node (see capture.hpp), and otherwise passes
// every call through. Dispatch follows the loader's layer interface, version 2.
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "capture.hpp"
#include "dispatch.hpp"

namespace dv::vkhook {

namespace {

struct Device {
    DeviceTable table;
    std::unique_ptr<DeviceCapture> capture; // none: the device cannot export dmabufs, so calls only pass through
};

// Never destroyed: an app may exit with its devices alive, and then nothing may call into its driver.
std::mutex g_tables;
auto& g_instances = *new std::unordered_map<DispatchKey, InstanceTable>;
auto& g_devices = *new std::unordered_map<DispatchKey, std::unique_ptr<Device>>;

std::optional<InstanceTable> instance_of(const void* handle) {
    std::lock_guard lock(g_tables);
    auto it = g_instances.find(key_of(handle));
    return it == g_instances.end() ? std::nullopt : std::optional(it->second);
}

Device* device_of(const void* handle) {
    std::lock_guard lock(g_tables);
    auto it = g_devices.find(key_of(handle));
    return it == g_devices.end() ? nullptr : it->second.get();
}

template <class Info>
Info* find_link(const void* chain, VkStructureType type, VkLayerFunction function) {
    for (auto* node = static_cast<const Info*>(chain); node; node = static_cast<const Info*>(node->pNext)) {
        if (node->sType == type && node->function == function) return const_cast<Info*>(node);
    }
    return nullptr;
}

uint32_t major_minor(uint32_t version) {
    return VK_MAKE_API_VERSION(0, VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), 0);
}

// The app's device extensions, plus what exporting dmabufs needs when the device offers it.
struct CaptureExtensions {
    std::vector<const char*> names;
    bool capture = false;
    bool modifiers = false;
};

CaptureExtensions capture_extensions(const InstanceTable& instance, VkPhysicalDevice physical, const VkDeviceCreateInfo& info) {
    CaptureExtensions out;
    out.names.assign(info.ppEnabledExtensionNames, info.ppEnabledExtensionNames + info.enabledExtensionCount);
    VkPhysicalDeviceProperties props{};
    instance.GetPhysicalDeviceProperties(physical, &props);
    uint32_t version = std::min(major_minor(instance.api_version), major_minor(props.apiVersion));
    if (version < VK_API_VERSION_1_1 || !instance.GetPhysicalDeviceFormatProperties2 ||
        !instance.GetPhysicalDeviceImageFormatProperties2) {
        return out;
    }
    uint32_t count = 0;
    instance.EnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    instance.EnumerateDeviceExtensionProperties(physical, nullptr, &count, available.data());
    available.resize(count);
    auto offered = [&](const char* name) {
        return std::any_of(available.begin(), available.end(), [&](const auto& e) { return std::strcmp(e.extensionName, name) == 0; });
    };
    auto enable = [&](const char* name) {
        bool already = std::any_of(out.names.begin(), out.names.end(), [&](const char* n) { return std::strcmp(n, name) == 0; });
        if (!already) out.names.push_back(name);
    };
    if (!offered(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) || !offered(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) return out;
    enable(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    enable(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    out.capture = true;
    out.modifiers = version >= VK_API_VERSION_1_2 && offered(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    if (out.modifiers) enable(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    return out;
}

DeviceSupport support_of(const InstanceTable& instance, VkPhysicalDevice physical, bool modifiers) {
    DeviceSupport s;
    s.instance = instance;
    s.physical = physical;
    s.modifiers = modifiers;
    instance.GetPhysicalDeviceMemoryProperties(physical, &s.memory);
    uint32_t count = 0;
    instance.GetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    s.families.resize(count);
    instance.GetPhysicalDeviceQueueFamilyProperties(physical, &count, s.families.data());
    return s;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* alloc,
                                              VkInstance* instance) {
    auto* link = find_link<VkLayerInstanceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, VK_LAYER_LINK_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    VkResult result = create(info, alloc, instance);
    if (result != VK_SUCCESS) return result;
    InstanceTable table;
    table.load(*instance, gipa);
    const VkApplicationInfo* app = info->pApplicationInfo;
    if (app && app->apiVersion) table.api_version = app->apiVersion;
    std::lock_guard lock(g_tables);
    g_instances[key_of(*instance)] = table;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks* alloc) {
    auto table = instance_of(instance);
    if (!table) return;
    {
        std::lock_guard lock(g_tables);
        g_instances.erase(key_of(instance));
    }
    table->DestroyInstance(instance, alloc);
}

// The next vkCreateDevice is looked up with the instance that owns the physical device, as the loader requires.
VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
                                            const VkAllocationCallbacks* alloc, VkDevice* device) {
    auto* link = find_link<VkLayerDeviceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LAYER_LINK_INFO);
    auto* loader_data = find_link<VkLayerDeviceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LOADER_DATA_CALLBACK);
    auto instance = instance_of(physical);
    if (!link || !link->u.pLayerInfo || !instance) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(instance->instance, "vkCreateDevice"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkLayerDeviceLink* below = link->u.pLayerInfo->pNext;
    link->u.pLayerInfo = below;

    CaptureExtensions extensions = capture_extensions(*instance, physical, *info);
    VkDeviceCreateInfo with_capture = *info;
    with_capture.enabledExtensionCount = uint32_t(extensions.names.size());
    with_capture.ppEnabledExtensionNames = extensions.names.data();
    VkResult result = create(physical, &with_capture, alloc, device);
    if (result != VK_SUCCESS && extensions.capture) {
        // The layers below moved the link along; the app's own device is made without capture.
        link->u.pLayerInfo = below;
        extensions = {};
        result = create(physical, info, alloc, device);
    }
    if (result != VK_SUCCESS) return result;

    auto d = std::make_unique<Device>();
    d->table.load(*device, gdpa);
    d->table.SetDeviceLoaderData = loader_data ? loader_data->u.pfnSetDeviceLoaderData : nullptr;
    if (extensions.modifiers) {
        d->table.GetImageDrmFormatModifierPropertiesEXT = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
            gdpa(*device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    }
    bool can_capture = extensions.capture && d->table.complete() &&
                       (!extensions.modifiers || d->table.GetImageDrmFormatModifierPropertiesEXT);
    if (can_capture) d->capture = std::make_unique<DeviceCapture>(d->table, support_of(*instance, physical, extensions.modifiers));
    std::lock_guard lock(g_tables);
    g_devices[key_of(*device)] = std::move(d);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
    std::unique_ptr<Device> d;
    {
        std::lock_guard lock(g_tables);
        auto it = g_devices.find(key_of(device));
        if (it == g_devices.end()) return;
        d = std::move(it->second);
        g_devices.erase(it);
    }
    d->capture.reset();
    d->table.DestroyDevice(device, alloc);
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue) {
    Device* d = device_of(device);
    if (!d) return;
    d->table.GetDeviceQueue(device, family, index, queue);
    if (d->capture && *queue) d->capture->queue_obtained(*queue, family);
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue) {
    Device* d = device_of(device);
    if (!d) return;
    d->table.GetDeviceQueue2(device, info, queue);
    if (d->capture && *queue) d->capture->queue_obtained(*queue, info->queueFamilyIndex);
}

// Swapchain images are made readable by copies; a swapchain that cannot be is made as asked and not captured.
VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* info,
                                                  const VkAllocationCallbacks* alloc, VkSwapchainKHR* swapchain) {
    Device* d = device_of(device);
    if (!d) return VK_ERROR_INITIALIZATION_FAILED;
    if (!d->capture) return d->table.CreateSwapchainKHR(device, info, alloc, swapchain);
    VkSwapchainCreateInfoKHR readable = *info;
    readable.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkResult result = d->table.CreateSwapchainKHR(device, &readable, alloc, swapchain);
    if (result == VK_SUCCESS) {
        d->capture->swapchain_created(*swapchain, readable);
        return result;
    }
    if (readable.imageUsage == info->imageUsage) return result;
    return d->table.CreateSwapchainKHR(device, info, alloc, swapchain);
}

VKAPI_ATTR void VKAPI_CALL DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* alloc) {
    Device* d = device_of(device);
    if (!d) return;
    if (d->capture && swapchain) d->capture->swapchain_destroyed(swapchain);
    d->table.DestroySwapchainKHR(device, swapchain, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
    Device* d = device_of(queue);
    if (!d) return VK_ERROR_DEVICE_LOST;
    if (!d->capture) return d->table.QueuePresentKHR(queue, info);
    return d->capture->present(queue, *info);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name);

PFN_vkVoidFunction intercepted_device(std::string_view name) {
    if (name == "vkGetDeviceProcAddr") return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceProcAddr);
    if (name == "vkDestroyDevice") return reinterpret_cast<PFN_vkVoidFunction>(&DestroyDevice);
    if (name == "vkGetDeviceQueue") return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceQueue);
    if (name == "vkGetDeviceQueue2") return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceQueue2);
    if (name == "vkCreateSwapchainKHR") return reinterpret_cast<PFN_vkVoidFunction>(&CreateSwapchainKHR);
    if (name == "vkDestroySwapchainKHR") return reinterpret_cast<PFN_vkVoidFunction>(&DestroySwapchainKHR);
    if (name == "vkQueuePresentKHR") return reinterpret_cast<PFN_vkVoidFunction>(&QueuePresentKHR);
    return nullptr;
}

PFN_vkVoidFunction intercepted_instance(std::string_view name) {
    if (name == "vkCreateInstance") return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance);
    if (name == "vkDestroyInstance") return reinterpret_cast<PFN_vkVoidFunction>(&DestroyInstance);
    if (name == "vkCreateDevice") return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
    return nullptr;
}

// A function is intercepted only where the layers below offer it, so the app sees the same set either way.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    Device* d = device_of(device);
    if (!d) return nullptr;
    PFN_vkVoidFunction next = d->table.GetDeviceProcAddr(device, name);
    if (!next) return nullptr;
    PFN_vkVoidFunction ours = intercepted_device(name);
    return ours ? ours : next;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char* name) {
    if (std::string_view(name) == "vkGetInstanceProcAddr") return reinterpret_cast<PFN_vkVoidFunction>(&GetInstanceProcAddr);
    if (PFN_vkVoidFunction ours = intercepted_instance(name)) return ours;
    auto table = instance ? instance_of(instance) : std::nullopt;
    if (!table) return nullptr;
    PFN_vkVoidFunction next = table->GetInstanceProcAddr(instance, name);
    if (!next) return nullptr;
    PFN_vkVoidFunction ours = intercepted_device(name);
    return ours ? ours : next;
}

} // namespace

} // namespace dv::vkhook

extern "C" __attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* version) {
    constexpr uint32_t kInterfaceVersion = 2;
    if (!version || version->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || version->loaderLayerInterfaceVersion < kInterfaceVersion) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    version->loaderLayerInterfaceVersion = kInterfaceVersion;
    version->pfnGetInstanceProcAddr = dv::vkhook::GetInstanceProcAddr;
    version->pfnGetDeviceProcAddr = dv::vkhook::GetDeviceProcAddr;
    version->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}
