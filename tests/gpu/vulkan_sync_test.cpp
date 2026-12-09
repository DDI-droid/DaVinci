#include <doctest/doctest.h>

#include "render/vulkan_sync.hpp"

using namespace dv::render;

namespace {

constexpr VkPipelineStageFlags2 kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr VkPipelineStageFlags2 kShaders = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr VkPipelineStageFlags2 kIndirect = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;

const Want kComputeWrite{kCompute, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
const Want kShaderRead{kShaders, VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
const Want kShaderWrite{kShaders, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
const Want kIndirectRead{kIndirect, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT};

} // namespace

TEST_CASE("vulkan sync: a pass that reads a compute write as data and as indirect counts waits for it in both stages") {
    SyncState s;
    access(s, kComputeWrite, false);
    std::optional<Barrier> b = access(s, merge(kShaderRead, kIndirectRead), false);
    REQUIRE(b);
    CHECK(b->src_stage == kCompute);
    CHECK(b->src_access == VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    CHECK((b->dst_stage & kIndirect) == kIndirect);
    CHECK((b->dst_access & VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT) != 0);
    CHECK_FALSE(access(s, kIndirectRead, false));
}

TEST_CASE("vulkan sync: a read in another stage still waits for the write after one stage was made to wait") {
    SyncState s;
    access(s, kComputeWrite, false);
    REQUIRE(access(s, kShaderRead, false));
    std::optional<Barrier> b = access(s, kIndirectRead, false);
    REQUIRE(b);
    CHECK(b->src_access == VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    CHECK(b->dst_stage == kIndirect);
}

TEST_CASE("vulkan sync: a write keeps its place, so a later pass that reads waits for it however the write's pass also read") {
    SyncState s;
    access(s, merge(kShaderWrite, kShaderRead), false);
    std::optional<Barrier> b = access(s, kShaderRead, false);
    REQUIRE(b);
    CHECK(b->src_stage == kShaders);
    CHECK(b->src_access == VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

TEST_CASE("vulkan sync: a first write needs no barrier but is remembered; a write after reads waits for them") {
    SyncState s;
    CHECK_FALSE(access(s, {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT}, false));
    std::optional<Barrier> b = access(s, kComputeWrite, false);
    REQUIRE(b);
    CHECK(b->src_stage == VK_PIPELINE_STAGE_2_COPY_BIT);
    CHECK(b->src_access == VK_ACCESS_2_TRANSFER_WRITE_BIT);
    SyncState read_only;
    CHECK_FALSE(access(read_only, kShaderRead, false));
    b = access(read_only, kComputeWrite, false);
    REQUIRE(b);
    CHECK(b->src_stage == kShaders);
    CHECK(b->src_access == VK_ACCESS_2_NONE);
}

TEST_CASE("vulkan sync: a texture changes layout once, and a read in another stage after the change still waits") {
    SyncState s;
    Want sampled{VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    std::optional<Barrier> b = access(s, sampled, true);
    REQUIRE(b);
    CHECK(b->old_layout == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(b->new_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK_FALSE(access(s, sampled, true));
    Want computed{kCompute, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    b = access(s, computed, true);
    REQUIRE(b);
    CHECK(b->old_layout == b->new_layout);
}
