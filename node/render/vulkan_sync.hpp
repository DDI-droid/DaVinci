#pragma once
#include <vulkan/vulkan.h>

#include <optional>
#include <utility>
#include <vector>

// Which barrier each access to a Vulkan resource needs, worked out from what touched the resource before it.
namespace dv::render {

constexpr VkAccessFlags2 kWriteAccess = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                        VK_ACCESS_2_HOST_WRITE_BIT;
constexpr size_t kVisibleGrants = 8;

// What an access needs: the stages that make it, the kind of access, and for textures the layout.
struct Want {
    VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 access = VK_ACCESS_2_NONE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

// Since a resource's last write: that write, the stages that touched it after, and whom barriers made it visible to.
struct SyncState {
    VkPipelineStageFlags2 write_stage = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 write_access = VK_ACCESS_2_NONE;
    VkPipelineStageFlags2 read_stage = VK_PIPELINE_STAGE_2_NONE;
    std::vector<std::pair<VkPipelineStageFlags2, VkAccessFlags2>> visible;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct Barrier {
    VkPipelineStageFlags2 src_stage = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 src_access = VK_ACCESS_2_NONE;
    VkPipelineStageFlags2 dst_stage = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 dst_access = VK_ACCESS_2_NONE;
    VkImageLayout old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout new_layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

// The barrier this access needs, if any, and the state after it. A read waits for the last write unless that write
// is already visible to it; a write waits for every access since; a layout change counts as a write.
std::optional<Barrier> access(SyncState& s, const Want& w, bool texture);

// One access standing for several uses of a resource that no barrier can separate, such as those of one render pass.
Want merge(const Want& a, const Want& b);

} // namespace dv::render
