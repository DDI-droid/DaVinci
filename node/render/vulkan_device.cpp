#include "vulkan_device.hpp"
#include "vulkan_sync.hpp"

#include <fcntl.h>
#include <unistd.h>
#include <volk.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

namespace dv::render {

namespace {

constexpr uint32_t kApiVersion = VK_API_VERSION_1_3;
constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";
constexpr uint32_t kSetsPerPool = 256;
constexpr uint32_t kDescriptorsPerType = 1024;
constexpr uint64_t kMinBindingAlignment = 16;
// Buffers hold whole words, so a GPU fill or copy covers every byte.
constexpr uint64_t kWordBytes = 4;
constexpr uint32_t kIndirectDrawStride = sizeof(VkDrawIndirectCommand);
constexpr uint32_t kIndirectIndexedStride = sizeof(VkDrawIndexedIndirectCommand);
constexpr VkImageUsageFlags kViewUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
// Timestamps one submit can take; steps past them go untimed.
constexpr uint32_t kTimestamps = 4096;
constexpr double kNanosecondsPerMs = 1e6;
constexpr const char* kCopyStep = "copy";
constexpr const char* kFillStep = "fill";
constexpr const char* kTextureCopyStep = "texture copy";
// Counted in this order, as Vulkan returns pipeline statistics by bit.
constexpr VkQueryPipelineStatisticFlags kCounted =
    VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;

VkFormat vk_format(Format f) {
    switch (f) {
    case Format::RGBA8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
    case Format::RGBA16Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case Format::RGBA32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case Format::R8Unorm: return VK_FORMAT_R8_UNORM;
    case Format::R16Float: return VK_FORMAT_R16_SFLOAT;
    case Format::R32Float: return VK_FORMAT_R32_SFLOAT;
    case Format::RG16Float: return VK_FORMAT_R16G16_SFLOAT;
    case Format::RG32Float: return VK_FORMAT_R32G32_SFLOAT;
    case Format::R32Uint: return VK_FORMAT_R32_UINT;
    case Format::Depth32Float: return VK_FORMAT_D32_SFLOAT;
    case Format::RGBA8Srgb: return VK_FORMAT_R8G8B8A8_SRGB;
    }
    return VK_FORMAT_UNDEFINED;
}

VkPrimitiveTopology vk_topology(Topology t) {
    switch (t) {
    case Topology::Triangles: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case Topology::TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case Topology::Lines: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case Topology::LineStrip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case Topology::Points: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

VkShaderStageFlagBits vk_stage(Stage s) {
    return s == Stage::Vertex ? VK_SHADER_STAGE_VERTEX_BIT : s == Stage::Fragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_COMPUTE_BIT;
}

VkCullModeFlags vk_cull(Cull c) { return c == Cull::Back ? VK_CULL_MODE_BACK_BIT : c == Cull::Front ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE; }

VkDescriptorType vk_descriptor(ParamKind k) {
    switch (k) {
    case ParamKind::Uniform: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    case ParamKind::Storage:
    case ParamKind::StorageRW: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    case ParamKind::Texture: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    case ParamKind::StorageTexture: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    case ParamKind::Sampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
    }
    return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
}

VkSamplerAddressMode vk_address(Address a) {
    return a == Address::Repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : a == Address::Mirror ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                                                                                       : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
}

VkAttachmentLoadOp vk_load(Load l) {
    return l == Load::Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : l == Load::Discard ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
}

// Premultiplied colour: Over is src + dst * (1 - src.a) for colour and alpha alike.
VkPipelineColorBlendAttachmentState vk_blend(Blend b) {
    VkPipelineColorBlendAttachmentState s{};
    s.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if (b == Blend::Replace) return s;
    s.blendEnable = VK_TRUE;
    s.srcColorBlendFactor = s.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    s.dstColorBlendFactor = s.dstAlphaBlendFactor = b == Blend::Add ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    s.colorBlendOp = s.alphaBlendOp = VK_BLEND_OP_ADD;
    return s;
}

Want want_of(Access a, bool compute) {
    VkPipelineStageFlags2 shader = compute ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                           : VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    switch (a) {
    case Access::Uniform: return {shader, VK_ACCESS_2_UNIFORM_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
    case Access::StorageRead: return {shader, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
    case Access::StorageWrite:
        return {shader, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
    case Access::Sampled: return {shader, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    case Access::StorageTextureWrite:
        return {shader, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL};
    case Access::Index: return {VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
    case Access::Indirect: return {VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
    case Access::Color:
        return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    case Access::Depth:
        return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL};
    }
    return {shader, VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
}

constexpr Want kTransferRead{VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
constexpr Want kTransferWrite{VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL};
constexpr Want kHostRead{VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED};
// Every buffer can be copied from and to.
constexpr VkBufferUsageFlags kAnyBuffer = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

enum class ObjectKind : uint8_t { Free, Buffer, Texture, Sampler, Pipeline };

// Where memory lives: the GPU's own, the CPU's for the GPU to read, the CPU's for it to write, or the GPU's own opened by another library.
enum class Memory : uint8_t { Gpu, Upload, ReadBack, Shared };

// What one sending to the GPU holds until it is done.
struct Flight {
    VkCommandPool commands = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> pools;
    size_t pool_at = 0;
    uint64_t sending = 0;
};

struct Object {
    ObjectKind kind = ObjectKind::Free;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    uint64_t bytes = 0, allocated = 0;
    TextureInfo texture;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::vector<VkDescriptorSetLayout> sets;
    VkPipelineBindPoint bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS;
    SyncState state;
    // The recording that last used it, so a CPU write never changes what the GPU has yet to read.
    uint64_t used_in = 0;
    // A pipeline's entry points, which name its calls in step times.
    std::string step;
};

// What a buffer of another GPU looks like from here.
constexpr const char* kLikelyOtherGpu = ", so the program likely draws on another GPU";

std::string vk_error(const char* what, VkResult r) { return std::string(what) + " failed (" + std::to_string(int(r)) + ")"; }

std::string step_name(const PipelineInfo& info) {
    std::string out;
    for (const StageCode& s : info.stages) out += (out.empty() ? "" : "+") + s.entry;
    return out;
}

} // namespace

struct Modules;

struct VulkanDevice::Impl {
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    // Reaches a sending's number once the GPU is done with it.
    VkSemaphore timeline = VK_NULL_HANDLE;
    std::vector<Flight> flights;
    size_t flight = 0;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool recording = false, held = false;
    // The number the recording under way is sent with, and the newest one known to be done.
    uint64_t epoch = 1, finished = 0;
    PFN_vkGetMemoryFdKHR memory_fd = nullptr;
    PFN_vkGetMemoryFdPropertiesKHR memory_of_fd = nullptr;
    // The extension for importing dmabufs that the driver hasn't, or null.
    const char* lacks = nullptr;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceDriverProperties driver{};
    Limits limits;
    bool lost = false;
    // The first thing that failed since the last submit, which that submit reports.
    std::string failure;
    std::vector<Object> objects{Object{}};
    std::vector<DeviceHandle> free_handles;
    // What is released once the sending it goes with is done.
    std::vector<std::pair<uint64_t, Object>> dying;
    bool validating = false;
    bool synchronizing = false;
    std::atomic<uint32_t> errors{0};
    mutable std::mutex error_mu;
    std::string first_error;
    // Step timing: valid timestamp bits, ns per tick, whether recordings are timed, and the last submit's times.
    uint32_t timestamp_bits = 0;
    double tick_ns = 0;
    bool time_next = false, timing = false;
    VkQueryPool timestamps = VK_NULL_HANDLE;
    std::vector<std::string> marked;
    std::vector<StepTime> times;
    // Shader invocations over a timed submit, where the device has pipeline statistics.
    bool can_count = false;
    VkQueryPool statistics = VK_NULL_HANDLE;
    std::optional<Invocations> invocations;

    ~Impl();
    bool create_instance(bool validation, std::string* error);
    bool pick_device(const std::string& name, std::string* error);
    bool create_device(std::string* error);

    Object& at(DeviceHandle h) { return objects[h]; }
    DeviceHandle add(Object o);
    void release(Object& o);
    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;
    bool allocate(VkMemoryRequirements req, Memory where, Object& o);
    Object make_buffer(uint64_t bytes, VkBufferUsageFlags usage, Memory where);
    bool make_view(Object& o, VkFormat format, VkComponentMapping components);
    uint32_t planes_of(VkFormat format, uint64_t modifier) const;
    bool import_image(const DmaBuf& from, Object& o, std::string* error);
    bool import_memory(int fd, Object& o, std::string* error);
    void change_hands(Object& o, bool ours);
    bool make_flight();
    void begin();
    void retire(Object o);
    void collect();
    bool wait(uint64_t sending) const;
    uint64_t send();
    bool report(std::string* error);
    void mark(std::string_view step);
    void read_times();
    void read_invocations();
    void barrier(Object& o, const Barrier& b);
    void transition(Object& o, const Want& w);
    void transition_all(std::span<const Use> uses, bool compute);
    VkDescriptorSet allocate_set(VkDescriptorSetLayout layout);
    bool make_modules(const PipelineInfo& info, Modules& out, std::string& error);
    bool make_layout(const Shader& shader, VkShaderStageFlags stages, Object& o);
    VkResult make_compute(const Modules& modules, Object& o);
    VkResult make_graphics(const PipelineInfo& info, const Modules& modules, Object& o);
    VkDescriptorPool make_pool();
    void fail(std::string why);
    bool usable(DeviceHandle h, ObjectKind kind) const;
    bool bind(const Call& call, Object& pipe);
    bool finish(std::string* error);
};

namespace {

VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                          const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    if (!(severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)) return VK_FALSE;
    auto* impl = static_cast<VulkanDevice::Impl*>(user);
    std::lock_guard<std::mutex> g(impl->error_mu);
    if (impl->errors.fetch_add(1) == 0) impl->first_error = data->pMessage ? data->pMessage : "validation error";
    return VK_FALSE;
}

bool has_layer(const char* name) {
    uint32_t n = 0;
    vkEnumerateInstanceLayerProperties(&n, nullptr);
    std::vector<VkLayerProperties> layers(n);
    vkEnumerateInstanceLayerProperties(&n, layers.data());
    return std::any_of(layers.begin(), layers.end(), [&](const VkLayerProperties& l) { return std::strcmp(l.layerName, name) == 0; });
}

bool layer_has_extension(const char* layer, const char* extension) {
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(layer, &n, nullptr);
    std::vector<VkExtensionProperties> all(n);
    vkEnumerateInstanceExtensionProperties(layer, &n, all.data());
    return std::any_of(all.begin(), all.end(), [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, extension) == 0; });
}

bool device_has_extension(VkPhysicalDevice device, const char* extension) {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> all(n);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &n, all.data());
    return std::any_of(all.begin(), all.end(), [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, extension) == 0; });
}

int device_rank(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 0;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 1;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return 3;
    default: return 4;
    }
}

} // namespace

VulkanDevice::Impl::~Impl() {
    // Waiting for what is in flight by its number, because waiting for idle hangs under synchronization validation.
    if (device) {
        if (finished + 1 < epoch) wait(epoch - 1);
        for (Object& o : objects) release(o);
        for (auto& [sending, o] : dying) release(o);
        for (Flight& f : flights) {
            for (VkDescriptorPool p : f.pools) vkDestroyDescriptorPool(device, p, nullptr);
            vkDestroyCommandPool(device, f.commands, nullptr);
        }
        if (timestamps) vkDestroyQueryPool(device, timestamps, nullptr);
        if (statistics) vkDestroyQueryPool(device, statistics, nullptr);
        if (timeline) vkDestroySemaphore(device, timeline, nullptr);
        vkDestroyDevice(device, nullptr);
    }
    if (messenger) {
        auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy) destroy(instance, messenger, nullptr);
    }
    if (instance) vkDestroyInstance(instance, nullptr);
}

bool VulkanDevice::Impl::create_instance(bool validation, std::string* error) {
    if (volkInitialize() != VK_SUCCESS) {
        if (error) *error = "this machine has no Vulkan: libvulkan.so.1 is missing";
        return false;
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "davinci-node";
    app.pEngineName = "DaVinci";
    app.apiVersion = kApiVersion;
    std::vector<const char*> layers, extensions;
    bool validate = validation && has_layer(kValidationLayer);
    validating = validate;
    // Validation checks synchronization too, so a missing barrier is an error.
    VkValidationFeatureEnableEXT checks[] = {VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT};
    VkValidationFeaturesEXT features{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
    features.enabledValidationFeatureCount = uint32_t(std::size(checks));
    features.pEnabledValidationFeatures = checks;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    if (validate) {
        layers.push_back(kValidationLayer);
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        synchronizing = layer_has_extension(kValidationLayer, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
        if (synchronizing) {
            extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
            info.pNext = &features;
        }
    }
    info.pApplicationInfo = &app;
    info.enabledLayerCount = uint32_t(layers.size());
    info.ppEnabledLayerNames = layers.data();
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    if (VkResult r = vkCreateInstance(&info, nullptr, &instance); r != VK_SUCCESS) {
        if (error) *error = r == VK_ERROR_INCOMPATIBLE_DRIVER ? "this machine has no driver for Vulkan" : vk_error("vkCreateInstance", r);
        return false;
    }
    volkLoadInstance(instance);
    if (!validate) return true;
    VkDebugUtilsMessengerCreateInfoEXT m{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    m.pfnUserCallback = on_message;
    m.pUserData = this;
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
    if (create) create(instance, &m, nullptr, &messenger);
    return true;
}

bool VulkanDevice::Impl::pick_device(const std::string& name, std::string* error) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> all(n);
    vkEnumeratePhysicalDevices(instance, &n, all.data());
    int best = 1 << 30;
    for (VkPhysicalDevice pd : all) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd, &p);
        if (p.apiVersion < kApiVersion) continue;
        if (!name.empty() && std::string(p.deviceName).find(name) == std::string::npos) continue;
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qs(nq);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qs.data());
        for (uint32_t q = 0; q < nq; ++q) {
            bool fits = (qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qs[q].queueFlags & VK_QUEUE_COMPUTE_BIT);
            if (!fits || device_rank(p.deviceType) >= best) continue;
            best = device_rank(p.deviceType);
            physical = pd;
            family = q;
            timestamp_bits = qs[q].timestampValidBits;
            break;
        }
    }
    if (!physical) {
        if (error) *error = "no Vulkan 1.3 device with a graphics and compute queue" + (name.empty() ? std::string() : " named " + name);
        return false;
    }
    vkGetPhysicalDeviceProperties(physical, &props);
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    tick_ns = props.limits.timestampPeriod;
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    driver.pNext = &p13;
    p2.pNext = &driver;
    vkGetPhysicalDeviceProperties2(physical, &p2);
    driver.pNext = nullptr;
    const VkPhysicalDeviceLimits& l = props.limits;
    limits = {l.maxImageDimension2D, p13.maxBufferSize, l.maxUniformBufferRange, l.maxStorageBufferRange,
              {l.maxComputeWorkGroupCount[0], l.maxComputeWorkGroupCount[1], l.maxComputeWorkGroupCount[2]}};
    return true;
}

bool VulkanDevice::Impl::create_device(std::string* error) {
    VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan11Features have11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    have11.pNext = &have13;
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    have.pNext = &have11;
    vkGetPhysicalDeviceFeatures2(physical, &have);
    // Require draw parameters for SV_VertexID and first-instance indirect draws.
    if (!have13.dynamicRendering || !have13.synchronization2 || !have11.shaderDrawParameters || !have.features.drawIndirectFirstInstance) {
        if (error) *error = "the device lacks dynamic rendering, synchronization2, shader draw parameters or indirect first instances";
        return false;
    }
    VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    want13.dynamicRendering = VK_TRUE;
    want13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan11Features want11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    want11.shaderDrawParameters = VK_TRUE;
    want11.pNext = &want13;
    VkPhysicalDeviceVulkan12Features want12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    want12.timelineSemaphore = VK_TRUE;
    want13.pNext = &want12;
    VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    want.pNext = &want11;
    // Out-of-range shader reads and writes stay in their buffer instead of being undefined.
    want.features.robustBufferAccess = have.features.robustBufferAccess;
    want.features.pipelineStatisticsQuery = have.features.pipelineStatisticsQuery;
    can_count = have.features.pipelineStatisticsQuery;
    want.features.drawIndirectFirstInstance = VK_TRUE;
    float priority = 1;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = family;
    q.queueCount = 1;
    q.pQueuePriorities = &priority;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.pNext = &want;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &q;
    // The first shares memory with another library, and all of them import another process's.
    const char* const shares[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                  VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    const bool can_share = device_has_extension(physical, shares[0]);
    const auto lacking = std::find_if_not(std::begin(shares), std::end(shares), [&](const char* e) { return device_has_extension(physical, e); });
    if (lacking != std::end(shares)) lacks = *lacking;
    info.enabledExtensionCount = lacks ? uint32_t(can_share) : uint32_t(std::size(shares));
    info.ppEnabledExtensionNames = shares;
    if (VkResult r = vkCreateDevice(physical, &info, nullptr, &device); r != VK_SUCCESS) {
        if (error) *error = vk_error("vkCreateDevice", r);
        return false;
    }
    vkGetDeviceQueue(device, family, 0, &queue);
    if (can_share) memory_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
    if (!lacks) memory_of_fd = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR"));
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    semaphore.pNext = &type;
    if (vkCreateSemaphore(device, &semaphore, nullptr, &timeline) == VK_SUCCESS && make_flight()) return true;
    if (error) *error = "the device made no semaphore or command buffer";
    return false;
}

bool VulkanDevice::Impl::make_flight() {
    Flight f;
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = family;
    if (vkCreateCommandPool(device, &pool, nullptr, &f.commands) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = f.commands;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    const bool made = vkAllocateCommandBuffers(device, &alloc, &f.cmd) == VK_SUCCESS;
    if (made) flights.push_back(std::move(f));
    else vkDestroyCommandPool(device, f.commands, nullptr);
    return made;
}

DeviceHandle VulkanDevice::Impl::add(Object o) {
    if (!free_handles.empty()) {
        DeviceHandle h = free_handles.back();
        free_handles.pop_back();
        objects[h] = std::move(o);
        return h;
    }
    objects.push_back(std::move(o));
    return DeviceHandle(objects.size() - 1);
}

void VulkanDevice::Impl::release(Object& o) {
    if (o.pipeline) vkDestroyPipeline(device, o.pipeline, nullptr);
    if (o.layout) vkDestroyPipelineLayout(device, o.layout, nullptr);
    for (VkDescriptorSetLayout s : o.sets) vkDestroyDescriptorSetLayout(device, s, nullptr);
    if (o.view) vkDestroyImageView(device, o.view, nullptr);
    if (o.image) vkDestroyImage(device, o.image, nullptr);
    if (o.buffer) vkDestroyBuffer(device, o.buffer, nullptr);
    if (o.sampler) vkDestroySampler(device, o.sampler, nullptr);
    if (o.memory) vkFreeMemory(device, o.memory, nullptr);
    o = Object{};
}

uint32_t VulkanDevice::Impl::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

bool VulkanDevice::Impl::allocate(VkMemoryRequirements req, Memory where, Object& o) {
    constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const bool host = where == Memory::Upload || where == Memory::ReadBack;
    VkMemoryPropertyFlags best = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (host) best = kHost;
    if (where == Memory::ReadBack) best |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t type = memory_type(req.memoryTypeBits, best);
    if (type == UINT32_MAX) type = memory_type(req.memoryTypeBits, host ? kHost : 0);
    if (type == UINT32_MAX) return false;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.buffer = o.buffer;
    VkExportMemoryAllocateInfo shared{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    shared.pNext = &dedicated;
    shared.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    if (where == Memory::Shared) info.pNext = &shared;
    info.allocationSize = req.size;
    info.memoryTypeIndex = type;
    if (vkAllocateMemory(device, &info, nullptr, &o.memory) != VK_SUCCESS) return false;
    o.allocated = req.size;
    if (host) vkMapMemory(device, o.memory, 0, VK_WHOLE_SIZE, 0, &o.mapped);
    return true;
}

Object VulkanDevice::Impl::make_buffer(uint64_t bytes, VkBufferUsageFlags usage, Memory where) {
    Object o;
    o.kind = ObjectKind::Buffer;
    o.bytes = bytes;
    VkExternalMemoryBufferCreateInfo shared{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    shared.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    if (where == Memory::Shared) info.pNext = &shared;
    info.size = bytes;
    info.usage = usage;
    if (vkCreateBuffer(device, &info, nullptr, &o.buffer) != VK_SUCCESS) return Object{};
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, o.buffer, &req);
    if (!allocate(req, where, o)) {
        release(o);
        return Object{};
    }
    vkBindBufferMemory(device, o.buffer, o.memory, 0);
    return o;
}

// Releases it now, or once the GPU is done with the last sending that can use it.
void VulkanDevice::Impl::retire(Object o) {
    const uint64_t last = recording ? epoch : epoch - 1;
    if (last <= finished) release(o);
    else dying.emplace_back(last, std::move(o));
}

void VulkanDevice::Impl::collect() {
    if (finished + 1 < epoch) vkGetSemaphoreCounterValue(device, timeline, &finished);
    std::erase_if(dying, [&](auto& d) {
        const bool done = d.first <= finished;
        if (done) release(d.second);
        return done;
    });
}

void VulkanDevice::Impl::begin() {
    if (recording) return;
    collect();
    const auto free = std::find_if(flights.begin(), flights.end(), [&](const Flight& f) { return f.sending <= finished; });
    flight = size_t(free - flights.begin());
    if (free == flights.end() && !make_flight()) {
        fail("no memory for another command buffer");
        wait(epoch - 1);
        flight = 0;
    }
    Flight& f = flights[flight];
    vkResetCommandPool(device, f.commands, 0);
    for (VkDescriptorPool p : f.pools) vkResetDescriptorPool(device, p, 0);
    f.pool_at = 0;
    cmd = f.cmd;
    VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &info);
    recording = true;
    timing = time_next;
    marked.clear();
    if (!timing) return;
    vkCmdResetQueryPool(cmd, timestamps, 0, kTimestamps);
    if (statistics) {
        vkCmdResetQueryPool(cmd, statistics, 0, 1);
        vkCmdBeginQuery(cmd, statistics, 0, 0);
    }
    mark({});
}

// A timestamp once every command recorded so far has finished.
void VulkanDevice::Impl::mark(std::string_view step) {
    if (!timing || marked.size() == kTimestamps) return;
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, timestamps, uint32_t(marked.size()));
    marked.emplace_back(step);
}

void VulkanDevice::Impl::read_times() {
    if (marked.size() < 2) return;
    std::vector<uint64_t> ticks(marked.size());
    VkResult r = vkGetQueryPoolResults(device, timestamps, 0, uint32_t(ticks.size()), ticks.size() * sizeof(uint64_t), ticks.data(),
                                       sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (r != VK_SUCCESS) return;
    uint64_t valid = timestamp_bits >= 64 ? ~uint64_t(0) : (uint64_t(1) << timestamp_bits) - 1;
    for (size_t i = 1; i < ticks.size(); ++i)
        times.push_back({marked[i], double((ticks[i] - ticks[i - 1]) & valid) * tick_ns / kNanosecondsPerMs});
}

void VulkanDevice::Impl::read_invocations() {
    uint64_t counts[2] = {};
    VkResult r = vkGetQueryPoolResults(device, statistics, 0, 1, sizeof(counts), counts, sizeof(counts), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (r == VK_SUCCESS) invocations = Invocations{counts[0], counts[1]};
}

void VulkanDevice::Impl::barrier(Object& o, const Barrier& b) {
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    if (o.kind == ObjectKind::Texture) {
        ib.srcStageMask = b.src_stage;
        ib.srcAccessMask = b.src_access;
        ib.dstStageMask = b.dst_stage;
        ib.dstAccessMask = b.dst_access;
        ib.oldLayout = b.old_layout;
        ib.newLayout = b.new_layout;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = o.image;
        ib.subresourceRange = {o.aspect, 0, 1, 0, 1};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &ib;
    } else {
        bb.srcStageMask = b.src_stage;
        bb.srcAccessMask = b.src_access;
        bb.dstStageMask = b.dst_stage;
        bb.dstAccessMask = b.dst_access;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = o.buffer;
        bb.size = VK_WHOLE_SIZE;
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &bb;
    }
    vkCmdPipelineBarrier2(cmd, &dep);
}

void VulkanDevice::Impl::transition(Object& o, const Want& w) {
    o.used_in = epoch;
    if (std::optional<Barrier> b = access(o.state, w, o.kind == ObjectKind::Texture)) barrier(o, *b);
}

// One access per resource for a whole render pass or dispatch, which no barrier can split.
void VulkanDevice::Impl::transition_all(std::span<const Use> uses, bool compute) {
    std::vector<std::pair<DeviceHandle, Want>> merged;
    for (const Use& u : uses) {
        Want w = want_of(u.access, compute);
        auto it = std::find_if(merged.begin(), merged.end(), [&](const auto& m) { return m.first == u.resource; });
        if (it == merged.end()) {
            merged.push_back({u.resource, w});
            continue;
        }
        it->second = merge(it->second, w);
    }
    for (auto& [h, w] : merged) transition(at(h), w);
}

VkDescriptorPool VulkanDevice::Impl::make_pool() {
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kDescriptorsPerType}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kDescriptorsPerType},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kDescriptorsPerType},  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kDescriptorsPerType},
        {VK_DESCRIPTOR_TYPE_SAMPLER, kDescriptorsPerType},
    };
    VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    info.maxSets = kSetsPerPool;
    info.poolSizeCount = uint32_t(std::size(sizes));
    info.pPoolSizes = sizes;
    VkDescriptorPool p = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(device, &info, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}

// A set from the pools in use, then from a new pool; none when even a new pool cannot hold it.
VkDescriptorSet VulkanDevice::Impl::allocate_set(VkDescriptorSetLayout layout) {
    Flight& f = flights[flight];
    for (;; ++f.pool_at) {
        bool fresh = f.pool_at == f.pools.size();
        if (fresh) {
            VkDescriptorPool p = make_pool();
            if (!p) return VK_NULL_HANDLE;
            f.pools.push_back(p);
        }
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = f.pools[f.pool_at];
        info.descriptorSetCount = 1;
        info.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vkAllocateDescriptorSets(device, &info, &set) == VK_SUCCESS) return set;
        if (fresh) return VK_NULL_HANDLE;
    }
}

void VulkanDevice::Impl::fail(std::string why) {
    if (failure.empty()) failure = std::move(why);
}

bool VulkanDevice::Impl::usable(DeviceHandle h, ObjectKind kind) const { return h != kNoHandle && h < objects.size() && objects[h].kind == kind; }

bool VulkanDevice::Impl::bind(const Call& call, Object& pipe) {
    std::vector<VkDescriptorSet> sets;
    for (VkDescriptorSetLayout l : pipe.sets) {
        sets.push_back(allocate_set(l));
        if (!sets.back()) {
            fail("descriptor sets ran out");
            return false;
        }
    }
    vkCmdBindPipeline(cmd, pipe.bind_point, pipe.pipeline);
    if (pipe.sets.empty()) return true;
    std::vector<VkWriteDescriptorSet> writes;
    std::vector<VkDescriptorBufferInfo> buffers(call.bindings.size());
    std::vector<VkDescriptorImageInfo> images(call.bindings.size());
    for (size_t i = 0; i < call.bindings.size(); ++i) {
        const Binding& b = call.bindings[i];
        Object& r = at(b.resource);
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = sets[b.param->vulkan_set];
        w.dstBinding = b.param->vulkan_binding;
        w.descriptorCount = 1;
        w.descriptorType = vk_descriptor(b.param->kind);
        if (r.kind == ObjectKind::Buffer) {
            buffers[i] = {r.buffer, b.offset, b.size ? b.size : VK_WHOLE_SIZE};
            w.pBufferInfo = &buffers[i];
        } else if (r.kind == ObjectKind::Sampler) {
            images[i] = {r.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            w.pImageInfo = &images[i];
        } else {
            VkImageLayout layout = b.param->kind == ParamKind::StorageTexture ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            images[i] = {VK_NULL_HANDLE, r.view, layout};
            w.pImageInfo = &images[i];
        }
        writes.push_back(w);
    }
    vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    vkCmdBindDescriptorSets(cmd, pipe.bind_point, pipe.layout, 0, uint32_t(sets.size()), sets.data(), 0, nullptr);
    return true;
}

bool VulkanDevice::Impl::wait(uint64_t sending) const {
    VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    info.semaphoreCount = 1;
    info.pSemaphores = &timeline;
    info.pValues = &sending;
    return vkWaitSemaphores(device, &info, UINT64_MAX) == VK_SUCCESS;
}

// Sends the recording under way; its number, or 0 when the GPU took none, and then its command buffer is free again.
uint64_t VulkanDevice::Impl::send() {
    if (timing && statistics) vkCmdEndQuery(cmd, statistics, 0);
    vkEndCommandBuffer(cmd);
    recording = false;
    VkCommandBufferSubmitInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    commands.commandBuffer = cmd;
    VkSemaphoreSubmitInfo done{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    done.semaphore = timeline;
    done.value = epoch;
    done.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    info.commandBufferInfoCount = 1;
    info.pCommandBufferInfos = &commands;
    info.signalSemaphoreInfoCount = 1;
    info.pSignalSemaphoreInfos = &done;
    const VkResult r = lost ? VK_ERROR_DEVICE_LOST : vkQueueSubmit2(queue, 1, &info, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) {
        fail(vk_error(lost ? "the device was lost before; submitting" : "submitting", r));
        if (r == VK_ERROR_DEVICE_LOST) lost = true;
        return 0;
    }
    flights[flight].sending = epoch;
    return epoch++;
}

// Whether all went well since the last report, and what did not.
bool VulkanDevice::Impl::report(std::string* error) {
    const bool ok = failure.empty();
    if (error && !ok) *error = failure;
    failure.clear();
    return ok;
}

// Submits and waits; a lost device fails this and every later submit, and nothing stops the node.
bool VulkanDevice::Impl::finish(std::string* error) {
    times.clear();
    invocations.reset();
    if (recording) {
        const uint64_t sending = send();
        if (sending && !wait(sending)) {
            fail("the device was lost");
            lost = true;
        } else if (sending) {
            if (timing) read_times();
            if (timing && statistics) read_invocations();
            collect();
        }
    } else if (lost) {
        fail("the device was lost");
    }
    return report(error);
}

VulkanDevice::VulkanDevice(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
VulkanDevice::VulkanDevice(VulkanDevice&&) noexcept = default;
VulkanDevice::~VulkanDevice() = default;

std::unique_ptr<VulkanDevice> VulkanDevice::open(const VulkanOptions& options, std::string* error) {
    auto impl = std::make_unique<Impl>();
    if (!impl->create_instance(options.validation, error) || !impl->pick_device(options.device_name, error) || !impl->create_device(error))
        return nullptr;
    return std::unique_ptr<VulkanDevice>(new VulkanDevice(std::move(impl)));
}

std::string VulkanDevice::description() const {
    return std::string(impl_->props.deviceName) + ", " + impl_->driver.driverName + " " + impl_->driver.driverInfo;
}

bool VulkanDevice::validating() const { return impl_->validating && impl_->synchronizing; }

uint32_t VulkanDevice::validation_errors() const { return impl_->errors.load(); }

std::string VulkanDevice::first_validation_error() const {
    std::lock_guard<std::mutex> g(impl_->error_mu);
    return impl_->first_error;
}

void VulkanDevice::set_timing(bool on) {
    Impl& m = *impl_;
    if (on && !m.timestamps && can_time()) {
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = kTimestamps;
        if (vkCreateQueryPool(m.device, &info, nullptr, &m.timestamps) != VK_SUCCESS) m.timestamps = VK_NULL_HANDLE;
    }
    if (on && !m.statistics && m.can_count) {
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
        info.queryCount = 1;
        info.pipelineStatistics = kCounted;
        if (vkCreateQueryPool(m.device, &info, nullptr, &m.statistics) != VK_SUCCESS) m.statistics = VK_NULL_HANDLE;
    }
    m.time_next = on && m.timestamps;
}

bool VulkanDevice::can_time() const { return impl_->timestamp_bits != 0; }

std::vector<StepTime> VulkanDevice::step_times() const { return impl_->times; }

std::optional<Invocations> VulkanDevice::invocations() const { return impl_->invocations; }

Limits VulkanDevice::limits() const { return impl_->limits; }

uint32_t VulkanDevice::features() const { return kFeatureCompute | kFeatureIndirect | kFeatureDepth | kFeatureFloat32Targets | kFeaturePersistent; }

uint64_t VulkanDevice::binding_alignment() const {
    const VkPhysicalDeviceLimits& l = impl_->props.limits;
    return std::max({kMinBindingAlignment, uint64_t(l.minUniformBufferOffsetAlignment), uint64_t(l.minStorageBufferOffsetAlignment)});
}

std::array<uint8_t, 16> VulkanDevice::uuid() const {
    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    props.pNext = &id;
    vkGetPhysicalDeviceProperties2(impl_->physical, &props);
    std::array<uint8_t, 16> out{};
    static_assert(sizeof(id.deviceUUID) == sizeof(out));
    std::memcpy(out.data(), id.deviceUUID, sizeof(out));
    return out;
}

void VulkanDevice::hold(bool on) { impl_->held = on; }

uint64_t VulkanDevice::send(std::span<const DeviceHandle> read_back, std::string* error) {
    Impl& m = *impl_;
    m.begin();
    for (DeviceHandle h : read_back) m.transition(m.at(h), kHostRead);
    const uint64_t sending = m.send();
    return m.report(error) ? sending : 0;
}

bool VulkanDevice::wait(uint64_t sending) const { return impl_->wait(sending); }

bool VulkanDevice::lost() const { return impl_->lost; }

std::optional<ReadBack> VulkanDevice::create_read_back(uint64_t bytes) {
    Object o = impl_->make_buffer(align_up(bytes, kWordBytes), kAnyBuffer | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Memory::ReadBack);
    if (!o.buffer) return std::nullopt;
    const std::byte* mapped = static_cast<const std::byte*>(o.mapped);
    return ReadBack{impl_->add(std::move(o)), mapped};
}

std::optional<Shared> VulkanDevice::create_shared(uint64_t bytes) {
    Impl& m = *impl_;
    if (!m.memory_fd) return std::nullopt;
    Object o = m.make_buffer(align_up(bytes, kWordBytes), kAnyBuffer | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Memory::Shared);
    if (!o.buffer) return std::nullopt;
    VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    info.memory = o.memory;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    Shared out;
    out.allocated = o.allocated;
    if (m.memory_fd(m.device, &info, &out.fd) != VK_SUCCESS) {
        m.release(o);
        return std::nullopt;
    }
    out.buffer = m.add(std::move(o));
    return out;
}

void VulkanDevice::copy_rows(DeviceHandle from, uint64_t from_stride, DeviceHandle to, uint64_t to_stride, uint64_t row, uint32_t rows) {
    Impl& m = *impl_;
    if (!m.usable(from, ObjectKind::Buffer) || !m.usable(to, ObjectKind::Buffer)) return m.fail("a copy between buffers that do not exist");
    if (!rows || from_stride * (rows - 1) + row > m.at(from).bytes || to_stride * (rows - 1) + row > m.at(to).bytes) return m.fail("a copy outside a buffer");
    std::vector<VkBufferCopy> copies;
    for (uint32_t i = 0; i < rows; ++i) copies.push_back({i * from_stride, i * to_stride, row});
    m.begin();
    m.transition(m.at(from), kTransferRead);
    m.transition(m.at(to), kTransferWrite);
    vkCmdCopyBuffer(m.cmd, m.at(from).buffer, m.at(to).buffer, rows, copies.data());
    m.mark(kCopyStep);
}

DeviceHandle VulkanDevice::create_buffer(const BufferInfo& info) {
    VkBufferUsageFlags usage = kAnyBuffer;
    if (info.usage & kUseUniform) usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (info.usage & kUseStorage) usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (info.usage & kUseIndex) usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (info.usage & kUseIndirect) usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    const Memory where = info.usage & kUseUpload ? Memory::Upload : Memory::Gpu;
    Object o = impl_->make_buffer(align_up(std::max<uint64_t>(info.bytes, kMinBindingAlignment), kWordBytes), usage, where);
    return o.buffer ? impl_->add(std::move(o)) : kNoHandle;
}

DeviceHandle VulkanDevice::create_texture(const TextureInfo& info) {
    Impl& m = *impl_;
    bool depth = info.format == Format::Depth32Float;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (info.usage & kUseSampled) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (info.usage & kUseStorageTexture) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (info.usage & kUseAttachment) usage |= depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    Object o;
    o.kind = ObjectKind::Texture;
    o.texture = info;
    o.aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = vk_format(info.format);
    ii.extent = {info.width, info.height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(m.device, &ii, nullptr, &o.image) != VK_SUCCESS) return kNoHandle;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(m.device, o.image, &req);
    if (!m.allocate(req, Memory::Gpu, o)) {
        m.release(o);
        return kNoHandle;
    }
    vkBindImageMemory(m.device, o.image, o.memory, 0);
    // Only shaders and attachments see a texture through a view; a texture only copied to and from has none.
    if ((usage & kViewUsage) && !m.make_view(o, ii.format, {})) {
        m.release(o);
        return kNoHandle;
    }
    return m.add(std::move(o));
}

bool VulkanDevice::Impl::make_view(Object& o, VkFormat format, VkComponentMapping components) {
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = o.image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.components = components;
    info.subresourceRange = {o.aspect, 0, 1, 0, 1};
    return vkCreateImageView(device, &info, nullptr, &o.view) == VK_SUCCESS;
}

// How many planes a buffer with this modifier has; 0 when this GPU can't sample such one.
uint32_t VulkanDevice::Impl::planes_of(VkFormat format, uint64_t modifier) const {
    VkDrmFormatModifierPropertiesListEXT known{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 can{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
    can.pNext = &known;
    vkGetPhysicalDeviceFormatProperties2(physical, format, &can);
    std::vector<VkDrmFormatModifierPropertiesEXT> each(known.drmFormatModifierCount);
    known.pDrmFormatModifierProperties = each.data();
    vkGetPhysicalDeviceFormatProperties2(physical, format, &can);
    const auto at = std::find_if(each.begin(), each.end(), [&](const auto& m) {
        return m.drmFormatModifier == modifier && (m.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    });
    return at == each.end() ? 0 : at->drmFormatModifierPlaneCount;
}

// The image as the other process laid it out, if this GPU reads such a one.
bool VulkanDevice::Impl::import_image(const DmaBuf& from, Object& o, std::string* error) {
    const VkFormat format = from.blue_first ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    if (from.planes > DmaBuf::kPlanes || from.planes != planes_of(format, from.modifier)) {
        *error = std::string("it doesn't know how they are laid out") + kLikelyOtherGpu;
        return false;
    }
    std::array<VkSubresourceLayout, DmaBuf::kPlanes> planes{};
    for (uint32_t i = 0; i < from.planes; ++i) planes[i] = {from.offsets[i], 0, from.strides[i], 0, 0};
    VkImageDrmFormatModifierExplicitCreateInfoEXT layout{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    layout.drmFormatModifier = from.modifier;
    layout.drmFormatModifierPlaneCount = from.planes;
    layout.pPlaneLayouts = planes.data();
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.pNext = &layout;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.pNext = &external;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {from.width, from.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    if (const VkResult r = vkCreateImage(device, &info, nullptr, &o.image); r != VK_SUCCESS) {
        *error = vk_error("vkCreateImage", r);
        return false;
    }
    return import_memory(from.fd, o, error) && make_view(o, format, {{}, {}, {}, VK_COMPONENT_SWIZZLE_ONE});
}

bool VulkanDevice::Impl::import_memory(int fd, Object& o, std::string* error) {
    constexpr VkExternalMemoryHandleTypeFlagBits kDmaBuf = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, o.image, &req);
    VkMemoryFdPropertiesKHR can{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    const bool known = memory_of_fd(device, kDmaBuf, fd, &can) == VK_SUCCESS;
    const uint32_t type = known ? memory_type(req.memoryTypeBits & can.memoryTypeBits, 0) : UINT32_MAX;
    if (type == UINT32_MAX) {
        *error = std::string("it can't reach the memory they lie in") + kLikelyOtherGpu;
        return false;
    }
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = o.image;
    VkImportMemoryFdInfoKHR theirs{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    theirs.pNext = &dedicated;
    theirs.handleType = kDmaBuf;
    theirs.fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    info.pNext = &theirs;
    info.allocationSize = req.size;
    info.memoryTypeIndex = type;
    // The device owns the fd once it has taken it.
    if (const VkResult r = vkAllocateMemory(device, &info, nullptr, &o.memory); r != VK_SUCCESS) {
        ::close(theirs.fd);
        *error = vk_error("vkAllocateMemory", r);
        return false;
    }
    return vkBindImageMemory(device, o.image, o.memory, 0) == VK_SUCCESS;
}

DeviceHandle VulkanDevice::import_texture(const DmaBuf& from, std::string* error) {
    Impl& m = *impl_;
    if (m.lacks) {
        *error = std::string("its driver has no ") + m.lacks;
        return kNoHandle;
    }
    Object o;
    o.kind = ObjectKind::Texture;
    o.texture = {from.width, from.height, Format::RGBA8Unorm, kUseSampled};
    if (m.import_image(from, o, error)) return m.add(std::move(o));
    if (error->empty()) *error = "it has no memory for them";
    m.release(o);
    return kNoHandle;
}

// An imported image belongs to the foreign queue family, in the general layout, while the other process has it.
void VulkanDevice::Impl::change_hands(Object& o, bool ours) {
    const Want sampled = want_of(Access::Sampled, true);
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    (ours ? b.dstStageMask : b.srcStageMask) = sampled.stage;
    if (ours) b.dstAccessMask = sampled.access;
    b.oldLayout = ours ? VK_IMAGE_LAYOUT_GENERAL : sampled.layout;
    b.newLayout = ours ? sampled.layout : VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = ours ? VK_QUEUE_FAMILY_FOREIGN_EXT : family;
    b.dstQueueFamilyIndex = ours ? family : VK_QUEUE_FAMILY_FOREIGN_EXT;
    b.image = o.image;
    b.subresourceRange = {o.aspect, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
    o.used_in = epoch;
    o.state = {};
    o.state.layout = b.newLayout;
}

void VulkanDevice::borrow(DeviceHandle imported) {
    impl_->begin();
    impl_->change_hands(impl_->at(imported), true);
}

uint64_t VulkanDevice::hand_back(DeviceHandle imported, std::string* error) {
    impl_->begin();
    impl_->change_hands(impl_->at(imported), false);
    return send({}, error);
}

DeviceHandle VulkanDevice::create_sampler(const SamplerInfo& info) {
    Object o;
    o.kind = ObjectKind::Sampler;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = info.filter == Filter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = vk_address(info.address);
    si.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(impl_->device, &si, nullptr, &o.sampler) != VK_SUCCESS) return kNoHandle;
    return impl_->add(std::move(o));
}

// Shader modules and their stages, released when they go out of scope.
struct Modules {
    VkDevice device = VK_NULL_HANDLE;
    std::vector<VkShaderModule> modules;
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    ~Modules() {
        for (VkShaderModule mod : modules) vkDestroyShaderModule(device, mod, nullptr);
    }
};

bool VulkanDevice::Impl::make_modules(const PipelineInfo& info, Modules& out, std::string& error) {
    out.device = device;
    for (const StageCode& sc : info.stages) {
        if (sc.code.empty() || sc.code.size() % sizeof(uint32_t)) {
            error = "SPIR-V code is empty or not whole words";
            return false;
        }
        std::vector<uint32_t> words(sc.code.size() / sizeof(uint32_t));
        std::memcpy(words.data(), sc.code.data(), sc.code.size());
        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smi.codeSize = sc.code.size();
        smi.pCode = words.data();
        VkShaderModule mod = VK_NULL_HANDLE;
        if (VkResult r = vkCreateShaderModule(device, &smi, nullptr, &mod); r != VK_SUCCESS) {
            error = vk_error("vkCreateShaderModule", r);
            return false;
        }
        out.modules.push_back(mod);
        out.stages.push_back({VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, vk_stage(sc.stage), mod, sc.entry.c_str(), nullptr});
    }
    return true;
}

// One descriptor set layout per set the shader binds, every binding seen by every stage the pipeline runs.
bool VulkanDevice::Impl::make_layout(const Shader& shader, VkShaderStageFlags stages, Object& o) {
    uint32_t nsets = 0;
    for (const Param& p : shader.params) nsets = std::max(nsets, p.vulkan_set + 1);
    for (uint32_t s = 0; s < nsets; ++s) {
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (const Param& p : shader.params)
            if (p.vulkan_set == s) bindings.push_back({p.vulkan_binding, vk_descriptor(p.kind), 1, stages, nullptr});
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = uint32_t(bindings.size());
        li.pBindings = bindings.data();
        VkDescriptorSetLayout l = VK_NULL_HANDLE;
        if (vkCreateDescriptorSetLayout(device, &li, nullptr, &l) != VK_SUCCESS) return false;
        o.sets.push_back(l);
    }
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = uint32_t(o.sets.size());
    pli.pSetLayouts = o.sets.data();
    return vkCreatePipelineLayout(device, &pli, nullptr, &o.layout) == VK_SUCCESS;
}

VkResult VulkanDevice::Impl::make_compute(const Modules& modules, Object& o) {
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = modules.stages.at(0);
    ci.layout = o.layout;
    return vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &o.pipeline);
}

// Fixed state from the description; viewport and scissor are dynamic, set by each render pass.
VkResult VulkanDevice::Impl::make_graphics(const PipelineInfo& info, const Modules& modules, Object& o) {
    const Pipeline& state = *info.state;
    VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = vk_topology(state.topology);
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = vk_cull(state.cull);
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = state.depth != Depth::Off;
    ds.depthWriteEnable = state.depth == Depth::TestWrite;
    ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    std::vector<VkPipelineColorBlendAttachmentState> blends(info.colors.size(), vk_blend(state.blend));
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = uint32_t(blends.size());
    cb.pAttachments = blends.data();
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = uint32_t(std::size(dyn));
    dy.pDynamicStates = dyn;
    std::vector<VkFormat> formats;
    for (Format f : info.colors) formats.push_back(vk_format(f));
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = uint32_t(formats.size());
    ri.pColorAttachmentFormats = formats.data();
    ri.depthAttachmentFormat = info.has_depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &ri;
    gi.stageCount = uint32_t(modules.stages.size());
    gi.pStages = modules.stages.data();
    gi.pVertexInputState = &vin;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = o.layout;
    return vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, nullptr, &o.pipeline);
}

// Vulkan compiles on any thread; only add() touches what drawing does.
std::function<DeviceHandle()> VulkanDevice::compile_pipeline(const PipelineInfo& info, std::string* error) {
    Impl& m = *impl_;
    std::string why;
    Modules modules;
    if (!m.make_modules(info, modules, why)) {
        if (error) *error = why;
        return nullptr;
    }
    bool compute = info.state->is_compute();
    // One that nobody takes in goes with the last copy of what is returned.
    const std::shared_ptr<Object> made(new Object, [&m](Object* gone) {
        m.release(*gone);
        delete gone;
    });
    Object& o = *made;
    o.kind = ObjectKind::Pipeline;
    o.step = step_name(info);
    o.bind_point = compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
    VkShaderStageFlags stages = compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    if (m.make_layout(*info.shader, stages, o)) r = compute ? m.make_compute(modules, o) : m.make_graphics(info, modules, o);
    if (r != VK_SUCCESS) {
        if (error) *error = vk_error("creating the pipeline", r);
        return nullptr;
    }
    return [&m, made] { return m.add(std::exchange(*made, Object{})); };
}

void VulkanDevice::destroy(DeviceHandle h) {
    Impl& m = *impl_;
    if (h == kNoHandle || h >= m.objects.size() || m.objects[h].kind == ObjectKind::Free) return;
    m.retire(std::exchange(m.objects[h], Object{}));
    m.free_handles.push_back(h);
}

void VulkanDevice::write_buffer(DeviceHandle buffer, uint64_t offset, std::span<const std::byte> bytes) {
    Impl& m = *impl_;
    if (!m.usable(buffer, ObjectKind::Buffer) || offset + bytes.size() > m.at(buffer).bytes) return m.fail("a write outside any buffer");
    Object& o = m.at(buffer);
    m.collect();
    if (o.mapped && o.used_in <= m.finished) {
        std::memcpy(static_cast<std::byte*>(o.mapped) + offset, bytes.data(), bytes.size());
        return;
    }
    Object stage = m.make_buffer(bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);
    if (!stage.buffer) return m.fail("no memory to stage a buffer write");
    std::memcpy(stage.mapped, bytes.data(), bytes.size());
    m.begin();
    m.transition(o, kTransferWrite);
    VkBufferCopy copy{0, offset, bytes.size()};
    vkCmdCopyBuffer(m.cmd, stage.buffer, o.buffer, 1, &copy);
    m.mark(kCopyStep);
    m.retire(std::move(stage));
}

void VulkanDevice::zero_buffer(DeviceHandle buffer) {
    Impl& m = *impl_;
    if (!m.usable(buffer, ObjectKind::Buffer)) return m.fail("zeroing a buffer that does not exist");
    Object& o = m.at(buffer);
    m.begin();
    m.transition(o, kTransferWrite);
    vkCmdFillBuffer(m.cmd, o.buffer, 0, VK_WHOLE_SIZE, 0);
    m.mark(kFillStep);
}

void VulkanDevice::copy_buffer(DeviceHandle from, DeviceHandle to, uint64_t offset, uint64_t bytes) {
    Impl& m = *impl_;
    if (!m.usable(from, ObjectKind::Buffer) || !m.usable(to, ObjectKind::Buffer)) return m.fail("a copy between buffers that do not exist");
    if (offset + bytes > std::min(m.at(from).bytes, m.at(to).bytes)) return m.fail("a copy outside a buffer");
    m.begin();
    m.transition(m.at(from), kTransferRead);
    m.transition(m.at(to), kTransferWrite);
    const VkBufferCopy copy{offset, offset, bytes};
    vkCmdCopyBuffer(m.cmd, m.at(from).buffer, m.at(to).buffer, 1, &copy);
    m.mark(kCopyStep);
}

void VulkanDevice::write_rows(DeviceHandle texture, uint32_t first, std::span<const std::byte> pixels) {
    Impl& m = *impl_;
    if (!m.usable(texture, ObjectKind::Texture)) return m.fail("a write to a texture that does not exist");
    Object& o = m.at(texture);
    const uint64_t row = uint64_t(o.texture.width) * bytes_per_pixel(o.texture.format), rows = pixels.size() / row;
    if (pixels.size() % row || first + rows > o.texture.height) return m.fail("a texture write of the wrong size");
    Object stage = m.make_buffer(pixels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);
    if (!stage.buffer) return m.fail("no memory to stage a texture write");
    std::memcpy(stage.mapped, pixels.data(), pixels.size());
    m.begin();
    m.transition(o, kTransferWrite);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {o.aspect, 0, 0, 1};
    copy.imageOffset = {0, int32_t(first), 0};
    copy.imageExtent = {o.texture.width, uint32_t(rows), 1};
    vkCmdCopyBufferToImage(m.cmd, stage.buffer, o.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    m.mark(kTextureCopyStep);
    m.retire(std::move(stage));
}

void VulkanDevice::begin_render_pass(const RenderPassInfo& info) {
    Impl& m = *impl_;
    m.begin();
    for (const Target& t : info.colors)
        if (!m.usable(t.texture, ObjectKind::Texture)) m.fail("a render pass draws into a texture that does not exist");
    if (info.depth.texture && !m.usable(info.depth.texture, ObjectKind::Texture)) m.fail("a render pass has a depth texture that does not exist");
    m.transition_all(info.uses, false);
    std::vector<VkRenderingAttachmentInfo> colors;
    for (const Target& t : info.colors) {
        VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        a.imageView = m.at(t.texture).view;
        a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        a.loadOp = vk_load(t.load);
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.clearValue.color = {{t.clear.x, t.clear.y, t.clear.z, t.clear.w}};
        colors.push_back(a);
    }
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {info.width, info.height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = uint32_t(colors.size());
    ri.pColorAttachments = colors.data();
    if (info.depth.texture) {
        depth.imageView = m.at(info.depth.texture).view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = vk_load(info.depth.load);
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = {info.depth.clear.x, 0};
        ri.pDepthAttachment = &depth;
    }
    vkCmdBeginRendering(m.cmd, &ri);
    VkViewport vp{0, 0, float(info.width), float(info.height), 0, 1};
    VkRect2D scissor{{0, 0}, {info.width, info.height}};
    vkCmdSetViewport(m.cmd, 0, 1, &vp);
    vkCmdSetScissor(m.cmd, 0, 1, &scissor);
}

void VulkanDevice::end_render_pass() { vkCmdEndRendering(impl_->cmd); }

void VulkanDevice::execute(const Call& call) {
    Impl& m = *impl_;
    m.begin();
    if (!m.usable(call.pipeline, ObjectKind::Pipeline)) return m.fail("a call has no pipeline");
    for (const Use& u : call.uses)
        if (u.resource == kNoHandle || u.resource >= m.objects.size() || m.objects[u.resource].kind == ObjectKind::Free)
            return m.fail("a call uses a resource that does not exist");
    Object& pipe = m.at(call.pipeline);
    if (call.action == Action::Dispatch) m.transition_all(call.uses, true);
    if (!m.bind(call, pipe)) return;
    VkBuffer indirect = call.indirect ? m.at(call.indirect).buffer : VK_NULL_HANDLE;
    switch (call.action) {
    case Action::Draw:
        if (indirect) vkCmdDrawIndirect(m.cmd, indirect, call.indirect_offset, 1, kIndirectDrawStride);
        else vkCmdDraw(m.cmd, call.counts[0], call.counts[1], 0, 0);
        break;
    case Action::DrawIndexed:
        vkCmdBindIndexBuffer(m.cmd, m.at(call.indices).buffer, 0, VK_INDEX_TYPE_UINT32);
        if (indirect) vkCmdDrawIndexedIndirect(m.cmd, indirect, call.indirect_offset, 1, kIndirectIndexedStride);
        else vkCmdDrawIndexed(m.cmd, call.counts[0], call.counts[1], 0, 0, 0);
        break;
    case Action::Dispatch:
        if (indirect) vkCmdDispatchIndirect(m.cmd, indirect, call.indirect_offset);
        else vkCmdDispatch(m.cmd, call.counts[0], call.counts[1], call.counts[2]);
        break;
    }
    m.mark(pipe.step);
}

bool VulkanDevice::submit(std::string* error) { return impl_->held ? impl_->report(error) : impl_->finish(error); }

bool VulkanDevice::read_texture(DeviceHandle texture, std::vector<std::byte>& out) {
    Impl& m = *impl_;
    if (!m.usable(texture, ObjectKind::Texture)) return false;
    Object& o = m.at(texture);
    uint64_t bytes = uint64_t(o.texture.width) * o.texture.height * bytes_per_pixel(o.texture.format);
    Object stage = m.make_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::ReadBack);
    if (!stage.buffer) return false;
    m.begin();
    m.transition(o, kTransferRead);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {o.aspect, 0, 0, 1};
    copy.imageExtent = {o.texture.width, o.texture.height, 1};
    m.transition(stage, kTransferWrite);
    vkCmdCopyImageToBuffer(m.cmd, o.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage.buffer, 1, &copy);
    m.transition(stage, kHostRead);
    bool ok = m.finish(nullptr);
    if (ok) {
        out.resize(bytes);
        std::memcpy(out.data(), stage.mapped, bytes);
    }
    m.release(stage);
    return ok;
}

bool VulkanDevice::read_buffer(DeviceHandle buffer, uint64_t offset, uint64_t size, std::vector<std::byte>& out) {
    Impl& m = *impl_;
    if (!m.usable(buffer, ObjectKind::Buffer) || offset + size > m.at(buffer).bytes) return false;
    Object& o = m.at(buffer);
    Object stage = m.make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::ReadBack);
    if (!stage.buffer) return false;
    m.begin();
    m.transition(o, kTransferRead);
    m.transition(stage, kTransferWrite);
    VkBufferCopy copy{offset, 0, size};
    vkCmdCopyBuffer(m.cmd, o.buffer, stage.buffer, 1, &copy);
    m.transition(stage, kHostRead);
    bool ok = m.finish(nullptr);
    if (ok) {
        out.resize(size);
        std::memcpy(out.data(), stage.mapped, size);
    }
    m.release(stage);
    return ok;
}

} // namespace dv::render
