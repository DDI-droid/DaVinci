#include "vulkan_sync.hpp"

#include <algorithm>

namespace dv::render {

namespace {

bool visible_to(const SyncState& s, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
    return std::any_of(s.visible.begin(), s.visible.end(), [&](const auto& g) { return (g.first & stage) == stage && (g.second & access) == access; });
}

void seen(SyncState& s, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
    if (s.visible.size() == kVisibleGrants) s.visible.erase(s.visible.begin());
    s.visible.push_back({stage, access});
}

} // namespace

std::optional<Barrier> access(SyncState& s, const Want& w, bool texture) {
    VkAccessFlags2 writes = w.access & kWriteAccess, reads = w.access & ~kWriteAccess;
    VkImageLayout layout = texture ? w.layout : VK_IMAGE_LAYOUT_UNDEFINED;
    bool relayout = texture && s.layout != layout;
    bool unseen = s.write_stage && !visible_to(s, w.stage, reads);
    bool overwrites = writes && (s.write_stage || s.read_stage);
    std::optional<Barrier> b;
    if (relayout || unseen || overwrites) b = Barrier{s.write_stage | s.read_stage, s.write_access, w.stage, w.access, s.layout, layout};
    if (writes) {
        s = SyncState{w.stage, writes, VK_PIPELINE_STAGE_2_NONE, {}, layout};
        return b;
    }
    if (relayout) s = SyncState{w.stage, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_NONE, {}, layout};
    s.read_stage |= w.stage;
    if (b) seen(s, w.stage, reads);
    return b;
}

Want merge(const Want& a, const Want& b) {
    return {a.stage | b.stage, a.access | b.access, a.layout == b.layout ? a.layout : VK_IMAGE_LAYOUT_GENERAL};
}

} // namespace dv::render
