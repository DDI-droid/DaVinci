#include "capture.hpp"

#include <algorithm>
#include <limits>
#include <mutex>
#include <system_error>
#include <utility>

#include "connection.hpp"

namespace dv::vkhook {

namespace {

namespace display = process::display;
using Clock = std::chrono::steady_clock;

constexpr uint64_t kLinearModifier = 0; // DRM_FORMAT_MOD_LINEAR
constexpr VkImageSubresourceRange kColor{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageSubresourceLayers kColorLayers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
constexpr VkQueueFlags kTransferCapable = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;

// All capture state of the process: one swapchain is captured at a time, the one presented last.
std::mutex g_mutex;
struct Current {
    DeviceCapture* owner = nullptr;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    Ring* ring = nullptr;
} g_current;
uint64_t g_sequence = 0;

VkImageMemoryBarrier barrier(VkImage image, VkAccessFlags from, VkAccessFlags to, VkImageLayout old_layout,
                             VkImageLayout new_layout, uint32_t from_family = VK_QUEUE_FAMILY_IGNORED,
                             uint32_t to_family = VK_QUEUE_FAMILY_IGNORED) {
    return {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, from, to, old_layout, new_layout, from_family, to_family,
            image, kColor};
}

bool fits_u32(VkDeviceSize v) { return v <= std::numeric_limits<uint32_t>::max(); }

} // namespace

Ring::~Ring() {
    const DeviceTable& t = owner.table_;
    for (Slot& s : slots) {
        if (s.commands) t.FreeCommandBuffers(t.device, owner.pools_.at(s.commands_family), 1, &s.commands);
        if (s.copied) t.DestroyFence(t.device, s.copied, nullptr);
        if (s.image) t.DestroyImage(t.device, s.image, nullptr);
        if (s.memory) t.FreeMemory(t.device, s.memory, nullptr);
    }
    if (g_current.ring == this) g_current.ring = nullptr;
}

display::Frame Ring::frame(const Slot& s) const {
    display::Frame f;
    f.sequence = s.sequence;
    f.width = width;
    f.height = height;
    f.format = fourcc;
    f.planes = 1;
    f.modifier = s.modifier;
    f.offsets[0] = s.offset;
    f.strides[0] = s.stride;
    f.damage_width = int32_t(width);
    f.damage_height = int32_t(height);
    return f;
}

DeviceCapture::DeviceCapture(const DeviceTable& table, DeviceSupport support) : table_(table), support_(std::move(support)) {}

DeviceCapture::~DeviceCapture() {
    std::unique_lock lock(g_mutex);
    stopping_ = true;
    wake_.notify_all();
    if (waiter_.joinable()) {
        lock.unlock();
        waiter_.join();
        lock.lock();
    }
    for (auto& [handle, swapchain] : swapchains_) destroy(handle, swapchain);
    swapchains_.clear();
    if (g_current.owner == this) g_current = {};
    for (auto& [family, pool] : pools_) table_.DestroyCommandPool(table_.device, pool, nullptr);
}

void DeviceCapture::queue_obtained(VkQueue queue, uint32_t family) {
    std::lock_guard lock(g_mutex);
    queue_families_[queue] = family;
}

std::optional<Plan> DeviceCapture::plan_for(VkFormat format, VkCompositeAlphaFlagBitsKHR alpha) const {
    bool opaque = alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    uint32_t bgra = opaque ? display::fourcc('X', 'R', '2', '4') : display::fourcc('A', 'R', '2', '4');
    uint32_t rgba = opaque ? display::fourcc('X', 'B', '2', '4') : display::fourcc('A', 'B', '2', '4');
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return Plan{VK_FORMAT_B8G8R8A8_UNORM, bgra, false};
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        return Plan{VK_FORMAT_R8G8B8A8_UNORM, rgba, false};
    default:
        break;
    }
    VkFormatProperties props{};
    support_.instance.GetPhysicalDeviceFormatProperties(support_.physical, format, &props);
    if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return std::nullopt;
    return Plan{VK_FORMAT_B8G8R8A8_UNORM, bgra, true};
}

void DeviceCapture::swapchain_created(VkSwapchainKHR handle, const VkSwapchainCreateInfoKHR& info) {
    std::lock_guard lock(g_mutex);
    Swapchain sc;
    sc.extent = info.imageExtent;
    sc.plan = plan_for(info.imageFormat, info.compositeAlpha);
    uint32_t count = 0;
    if (table_.GetSwapchainImagesKHR(table_.device, handle, &count, nullptr) != VK_SUCCESS) sc.plan.reset();
    sc.images.resize(count);
    if (sc.plan && table_.GetSwapchainImagesKHR(table_.device, handle, &count, sc.images.data()) != VK_SUCCESS) sc.plan.reset();
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (size_t i = 0; sc.plan && i < sc.images.size(); ++i) {
        VkSemaphore s = VK_NULL_HANDLE;
        if (table_.CreateSemaphore(table_.device, &semaphore, nullptr, &s) != VK_SUCCESS) sc.plan.reset();
        else sc.copied.push_back(s);
    }
    swapchains_[handle] = std::move(sc);
}

void DeviceCapture::swapchain_destroyed(VkSwapchainKHR handle) {
    std::unique_lock lock(g_mutex);
    auto it = swapchains_.find(handle);
    if (it == swapchains_.end()) return;
    if (it->second.ring) wait_for_copies(*it->second.ring, lock);
    it = swapchains_.find(handle);
    if (it == swapchains_.end()) return;
    destroy(handle, it->second);
    swapchains_.erase(it);
}

// Copies that read the swapchain's images must end before it goes.
void DeviceCapture::wait_for_copies(const Ring& ring, std::unique_lock<std::mutex>& lock) {
    std::vector<VkFence> fences;
    for (const Slot& s : ring.slots) {
        if (s.state == Slot::State::Copying) fences.push_back(s.copied);
    }
    if (fences.empty()) return;
    lock.unlock();
    table_.WaitForFences(table_.device, uint32_t(fences.size()), fences.data(), VK_TRUE, UINT64_MAX);
    lock.lock();
}

void DeviceCapture::destroy(VkSwapchainKHR handle, Swapchain& sc) {
    if (g_current.owner == this && g_current.swapchain == handle) g_current = {};
    sc.ring.reset();
    for (VkSemaphore s : sc.copied) table_.DestroySemaphore(table_.device, s, nullptr);
    sc.copied.clear();
}

VkResult DeviceCapture::present(VkQueue queue, const VkPresentInfoKHR& info) {
    VkPresentInfoKHR forwarded = info;
    VkSemaphore copied = VK_NULL_HANDLE;
    {
        std::lock_guard lock(g_mutex);
        if (capture(queue, info, copied)) {
            forwarded.waitSemaphoreCount = 1;
            forwarded.pWaitSemaphores = &copied;
        }
    }
    return table_.QueuePresentKHR(queue, &forwarded);
}

bool DeviceCapture::capture(VkQueue queue, const VkPresentInfoKHR& info, VkSemaphore& copied) {
    if (info.swapchainCount == 0 || !Connection::get().open()) return false;
    release_returned();
    auto it = swapchains_.find(info.pSwapchains[0]);
    auto family = queue_families_.find(queue);
    if (it == swapchains_.end() || family == queue_families_.end()) return false;
    Swapchain& sc = it->second;
    uint32_t index = info.pImageIndices[0];
    if (!sc.plan || index >= sc.images.size() || !family_can(family->second, sc.plan->blit)) return false;
    retarget(it->first, sc);
    if (!sc.ring) {
        sc.ring = make_ring(sc);
        if (!sc.ring) {
            sc.plan.reset();
            return false;
        }
        g_current.ring = sc.ring.get();
    }
    Ring& ring = *sc.ring;
    size_t free = 0;
    while (free < ring.slots.size() && ring.slots[free].state != Slot::State::Free) ++free;
    if (free == ring.slots.size() || !prepare_commands(ring.slots[free], family->second) || !start_waiter()) return false;

    Slot& slot = ring.slots[free];
    if (!record(slot, sc, index, family->second)) return false;
    std::vector<VkPipelineStageFlags> stages(info.waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = info.waitSemaphoreCount;
    submit.pWaitSemaphores = info.pWaitSemaphores;
    submit.pWaitDstStageMask = stages.data();
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot.commands;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &sc.copied[index];
    if (table_.ResetFences(table_.device, 1, &slot.copied) != VK_SUCCESS) return false;
    if (table_.QueueSubmit(queue, 1, &submit, slot.copied) != VK_SUCCESS) return false;
    slot.state = Slot::State::Copying;
    pending_.push_back({sc.ring, free});
    wake_.notify_one();
    copied = sc.copied[index];
    return true;
}

// The swapchain presented last is the one captured; the ring of the one before goes once its copies end.
void DeviceCapture::retarget(VkSwapchainKHR handle, Swapchain& sc) {
    if (g_current.owner == this && g_current.swapchain == handle) return;
    if (g_current.owner) {
        auto old = g_current.owner->swapchains_.find(g_current.swapchain);
        if (old != g_current.owner->swapchains_.end()) old->second.ring.reset();
    }
    g_current = {this, handle, sc.ring.get()};
}

// Frames the node returned, or has held past the protocol's timeout, can take new copies.
void DeviceCapture::release_returned() {
    std::vector<uint64_t> returned = Connection::get().returned();
    if (!g_current.ring) return;
    auto now = Clock::now();
    for (Slot& s : g_current.ring->slots) {
        if (s.state != Slot::State::Held) continue;
        bool back = std::find(returned.begin(), returned.end(), s.sequence) != returned.end();
        if (back || now - s.sent_at > display::kFrameDoneTimeout) s.state = Slot::State::Free;
    }
}

bool DeviceCapture::family_can(uint32_t family, bool blit) const {
    if (family >= support_.families.size()) return false;
    VkQueueFlags flags = support_.families[family].queueFlags;
    return blit ? (flags & VK_QUEUE_GRAPHICS_BIT) != 0 : (flags & kTransferCapable) != 0;
}

std::shared_ptr<Ring> DeviceCapture::make_ring(const Swapchain& sc) {
    auto ring = std::make_shared<Ring>(*this);
    ring->width = sc.extent.width;
    ring->height = sc.extent.height;
    ring->fourcc = sc.plan->fourcc;
    if (ring->width == 0 || ring->height == 0 || ring->width > display::kMaxDimension || ring->height > display::kMaxDimension) {
        return nullptr;
    }
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (Slot& s : ring->slots) {
        if (!make_export_image(s, *sc.plan, sc.extent)) return nullptr;
        if (table_.CreateFence(table_.device, &fence, nullptr, &s.copied) != VK_SUCCESS) return nullptr;
    }
    return ring;
}

bool DeviceCapture::exportable(VkFormat format, VkImageTiling tiling, const uint64_t* modifier, VkExtent2D extent) const {
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
    drm.drmFormatModifier = modifier ? *modifier : kLinearModifier;
    drm.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    external.pNext = modifier ? &drm : nullptr;
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    info.pNext = &external;
    info.format = format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = tiling;
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkExternalImageFormatProperties external_props{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    props.pNext = &external_props;
    if (support_.instance.GetPhysicalDeviceImageFormatProperties2(support_.physical, &info, &props) != VK_SUCCESS) return false;
    const VkExtent3D& max = props.imageFormatProperties.maxExtent;
    return (external_props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
           max.width >= extent.width && max.height >= extent.height;
}

// Single-plane modifiers the image can be exported with; the driver picks among them.
std::vector<uint64_t> DeviceCapture::exportable_modifiers(VkFormat format, VkFormatFeatureFlags needed, VkExtent2D extent) const {
    VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 props{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
    props.pNext = &list;
    support_.instance.GetPhysicalDeviceFormatProperties2(support_.physical, format, &props);
    std::vector<VkDrmFormatModifierPropertiesEXT> all(list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = all.data();
    support_.instance.GetPhysicalDeviceFormatProperties2(support_.physical, format, &props);
    all.resize(list.drmFormatModifierCount);
    std::vector<uint64_t> usable;
    for (const auto& m : all) {
        bool one_plane = m.drmFormatModifierPlaneCount == 1;
        if (one_plane && (m.drmFormatModifierTilingFeatures & needed) == needed &&
            exportable(format, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, &m.drmFormatModifier, extent)) {
            usable.push_back(m.drmFormatModifier);
        }
    }
    return usable;
}

std::optional<uint32_t> DeviceCapture::memory_type(uint32_t allowed) const {
    std::optional<uint32_t> any;
    for (uint32_t i = 0; i < support_.memory.memoryTypeCount; ++i) {
        if (!(allowed & (1u << i))) continue;
        if (support_.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) return i;
        if (!any) any = i;
    }
    return any;
}

bool DeviceCapture::make_export_image(Slot& s, const Plan& plan, VkExtent2D extent) {
    VkFormatFeatureFlags needed = plan.blit ? VK_FORMAT_FEATURE_BLIT_DST_BIT : VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    std::vector<uint64_t> modifiers;
    if (support_.modifiers) modifiers = exportable_modifiers(plan.format, needed, extent);
    bool with_modifier = !modifiers.empty();
    if (!with_modifier) {
        VkFormatProperties props{};
        support_.instance.GetPhysicalDeviceFormatProperties(support_.physical, plan.format, &props);
        if ((props.linearTilingFeatures & needed) != needed) return false;
        if (!exportable(plan.format, VK_IMAGE_TILING_LINEAR, nullptr, extent)) return false;
    }

    VkImageDrmFormatModifierListCreateInfoEXT list{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
    list.drmFormatModifierCount = uint32_t(modifiers.size());
    list.pDrmFormatModifiers = modifiers.data();
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.pNext = with_modifier ? &list : nullptr;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.pNext = &external;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = plan.format;
    image.extent = {extent.width, extent.height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = with_modifier ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (table_.CreateImage(table_.device, &image, nullptr, &s.image) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    table_.GetImageMemoryRequirements(table_.device, s.image, &req);
    auto type = memory_type(req.memoryTypeBits);
    if (!type) return false;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = s.image;
    VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    exported.pNext = &dedicated;
    exported.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.pNext = &exported;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = *type;
    if (table_.AllocateMemory(table_.device, &alloc, nullptr, &s.memory) != VK_SUCCESS) return false;
    if (table_.BindImageMemory(table_.device, s.image, s.memory, 0) != VK_SUCCESS) return false;

    VkMemoryGetFdInfoKHR get_fd{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    get_fd.memory = s.memory;
    get_fd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd = -1;
    if (table_.GetMemoryFdKHR(table_.device, &get_fd, &fd) != VK_SUCCESS) return false;
    s.dmabuf = process::Fd(fd);

    VkImageSubresource plane{with_modifier ? VkImageAspectFlags(VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT)
                                           : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 0};
    VkSubresourceLayout layout{};
    table_.GetImageSubresourceLayout(table_.device, s.image, &plane, &layout);
    if (!fits_u32(layout.offset) || !fits_u32(layout.rowPitch)) return false;
    s.offset = uint32_t(layout.offset);
    s.stride = uint32_t(layout.rowPitch);
    s.modifier = kLinearModifier;
    if (with_modifier) {
        VkImageDrmFormatModifierPropertiesEXT chosen{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
        if (table_.GetImageDrmFormatModifierPropertiesEXT(table_.device, s.image, &chosen) != VK_SUCCESS) return false;
        s.modifier = chosen.drmFormatModifier;
    }
    return true;
}

// A slot's commands come from a pool of the presenting queue's family.
bool DeviceCapture::prepare_commands(Slot& s, uint32_t family) {
    if (s.commands && s.commands_family == family) return true;
    if (s.commands) table_.FreeCommandBuffers(table_.device, pools_.at(s.commands_family), 1, &s.commands);
    s.commands = VK_NULL_HANDLE;
    auto pool = pools_.find(family);
    if (pool == pools_.end()) {
        VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        info.queueFamilyIndex = family;
        VkCommandPool created = VK_NULL_HANDLE;
        if (table_.CreateCommandPool(table_.device, &info, nullptr, &created) != VK_SUCCESS) return false;
        pool = pools_.emplace(family, created).first;
    }
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = pool->second;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    if (table_.AllocateCommandBuffers(table_.device, &alloc, &commands) != VK_SUCCESS) return false;
    s.commands = commands;
    s.commands_family = family;
    // A command buffer this layer made needs the loader's dispatch pointer, as the loader's own would have.
    return table_.SetDeviceLoaderData(table_.device, commands) == VK_SUCCESS;
}

bool DeviceCapture::record(Slot& s, const Swapchain& sc, uint32_t index, uint32_t family) {
    VkImage source = sc.images[index];
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (table_.BeginCommandBuffer(s.commands, &begin) != VK_SUCCESS) return false;
    VkImageMemoryBarrier before[] = {
        barrier(source, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
        barrier(s.image, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)};
    table_.CmdPipelineBarrier(s.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                              nullptr, 2, before);
    if (sc.plan->blit) {
        VkOffset3D end{int32_t(sc.extent.width), int32_t(sc.extent.height), 1};
        VkImageBlit region{kColorLayers, {{0, 0, 0}, end}, kColorLayers, {{0, 0, 0}, end}};
        table_.CmdBlitImage(s.commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    } else {
        VkImageCopy region{kColorLayers, {0, 0, 0}, kColorLayers, {0, 0, 0}, {sc.extent.width, sc.extent.height, 1}};
        table_.CmdCopyImage(s.commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    // The exported image is released to the node, outside Vulkan.
    VkImageMemoryBarrier after[] = {
        barrier(source, VK_ACCESS_TRANSFER_READ_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR),
        barrier(s.image, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                family, VK_QUEUE_FAMILY_EXTERNAL)};
    table_.CmdPipelineBarrier(s.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                              nullptr, 0, nullptr, 2, after);
    return table_.EndCommandBuffer(s.commands) == VK_SUCCESS;
}

bool DeviceCapture::start_waiter() {
    if (waiter_.joinable()) return true;
    try {
        waiter_ = std::thread(&DeviceCapture::wait_loop, this);
    } catch (const std::system_error&) {
        return false;
    }
    return true;
}

// Sends each copy once its fence has signalled, in the order they were made.
void DeviceCapture::wait_loop() {
    std::unique_lock lock(g_mutex);
    for (;;) {
        wake_.wait(lock, [&] { return stopping_ || !pending_.empty(); });
        if (pending_.empty()) return;
        Pending p = std::move(pending_.front());
        pending_.pop_front();
        VkFence fence = p.ring->slots[p.slot].copied;
        lock.unlock();
        bool copied = table_.WaitForFences(table_.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
        lock.lock();
        deliver(p, copied);
    }
}

void DeviceCapture::deliver(const Pending& p, bool copied) {
    Slot& s = p.ring->slots[p.slot];
    s.state = Slot::State::Free;
    if (!copied || g_current.ring != p.ring.get()) return;
    s.sequence = ++g_sequence;
    if (!Connection::get().send(p.ring->frame(s), s.dmabuf.get())) return;
    s.state = Slot::State::Held;
    s.sent_at = Clock::now();
}

} // namespace dv::vkhook
