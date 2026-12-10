#pragma once
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"
#include "dispatch.hpp"

namespace dv::vkhook {

// What a device offers capture, found when it is created.
struct DeviceSupport {
    InstanceTable instance;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    bool modifiers = false; // VK_EXT_image_drm_format_modifier is enabled
    VkPhysicalDeviceMemoryProperties memory{};
    std::vector<VkQueueFamilyProperties> families;
};

// How a swapchain's images become one of the node's formats.
struct Plan {
    VkFormat format;  // of the exported images
    uint32_t fourcc;  // DRM format the node is told
    bool blit;        // converted by a blit, not copied byte for byte
};

class DeviceCapture;

// One exported image a presented image is copied into, sent to the node and held there until FrameDone.
struct Slot {
    enum class State { Free, Copying, Held };
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    process::Fd dmabuf;
    uint32_t offset = 0, stride = 0;
    uint64_t modifier = 0;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    uint32_t commands_family = 0;
    VkFence copied = VK_NULL_HANDLE;
    State state = State::Free;
    uint64_t sequence = 0;
    std::chrono::steady_clock::time_point sent_at{};
};

// The exported images of the swapchain being captured; kept alive by copies still in flight.
struct Ring {
    DeviceCapture& owner;
    uint32_t width = 0, height = 0, fourcc = 0;
    std::array<Slot, process::display::kMaxFramesInFlight> slots{};

    explicit Ring(DeviceCapture& o) : owner(o) {}
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;
    ~Ring();
    process::display::Frame frame(const Slot& s) const;
};

struct Swapchain {
    std::vector<VkImage> images;
    std::vector<VkSemaphore> copied; // per image: signalled by the copy, waited on by the app's present
    VkExtent2D extent{};
    std::optional<Plan> plan;        // none: not captured
    std::shared_ptr<Ring> ring;
};

// Capture for one VkDevice: copies each presented image of the process's current swapchain into a ring of
// exported images, and a thread of its own sends each to the node once the copy's fence has signalled.
class DeviceCapture {
public:
    DeviceCapture(const DeviceTable& table, DeviceSupport support);
    DeviceCapture(const DeviceCapture&) = delete;
    DeviceCapture& operator=(const DeviceCapture&) = delete;
    ~DeviceCapture();

    void queue_obtained(VkQueue queue, uint32_t family);
    void swapchain_created(VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& info);
    void swapchain_destroyed(VkSwapchainKHR swapchain);
    // Copies the presented image when it can, then presents through the next layer.
    VkResult present(VkQueue queue, const VkPresentInfoKHR& info);

private:
    friend struct Ring;
    struct Pending {
        std::shared_ptr<Ring> ring;
        size_t slot;
    };

    bool capture(VkQueue queue, const VkPresentInfoKHR& info, VkSemaphore& copied);
    std::optional<Plan> plan_for(VkFormat format, VkCompositeAlphaFlagBitsKHR alpha) const;
    std::shared_ptr<Ring> make_ring(const Swapchain& swapchain);
    bool make_export_image(Slot& slot, const Plan& plan, VkExtent2D extent);
    bool exportable(VkFormat format, VkImageTiling tiling, const uint64_t* modifier, VkExtent2D extent) const;
    std::vector<uint64_t> exportable_modifiers(VkFormat format, VkFormatFeatureFlags needed, VkExtent2D extent) const;
    std::optional<uint32_t> memory_type(uint32_t allowed) const;
    bool family_can(uint32_t family, bool blit) const;
    bool prepare_commands(Slot& slot, uint32_t family);
    bool record(Slot& slot, const Swapchain& swapchain, uint32_t index, uint32_t family);
    void retarget(VkSwapchainKHR handle, Swapchain& swapchain);
    void release_returned();
    bool start_waiter();
    void wait_loop();
    void deliver(const Pending& pending, bool copied);
    void wait_for_copies(const Ring& ring, std::unique_lock<std::mutex>& lock);
    void destroy(VkSwapchainKHR handle, Swapchain& swapchain);

    DeviceTable table_;
    DeviceSupport support_;
    std::unordered_map<VkQueue, uint32_t> queue_families_;
    std::unordered_map<uint32_t, VkCommandPool> pools_;
    std::unordered_map<VkSwapchainKHR, Swapchain> swapchains_;
    std::deque<Pending> pending_;
    std::condition_variable wake_;
    std::thread waiter_;
    bool stopping_ = false;
};

} // namespace dv::vkhook
