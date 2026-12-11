// The GPU scene's compute passes: every item culled against the view, the visible ones compacted in draw order, then
// each segment's indirect draw written. Kept apart from scene.slang's draw, since Metal refuses groupshared memory in a
// draw entry point. render/ready_made.cpp binds these parameters.
import davinci;
import scene_data;

// Items one workgroup culls and compacts: [numthreads] below and kSceneGroup in render/ready_made.cpp match it.
static const uint kGroup = 256;
// The margin culling keeps for the pixel scene.slang grows each outline's quad by.
static const float kCullMarginPixels = 2.0;
static const float kFar = 3.0e38;

ConstantBuffer<View> view;
ConstantBuffer<SceneCounts> counts;
StructuredBuffer<Item> items;
StructuredBuffer<Element> elements;
StructuredBuffer<uint> order;
StructuredBuffer<uint2> segments;
RWStructuredBuffer<uint> visible_out;
StructuredBuffer<uint> visible;
RWStructuredBuffer<uint> block_counts_out;
StructuredBuffer<uint> block_counts;
RWStructuredBuffer<uint> block_offsets_out;
StructuredBuffer<uint> block_offsets;
RWStructuredBuffer<uint> prefix_out;
StructuredBuffer<uint> prefix;
RWStructuredBuffer<uint> compacted_out;
RWStructuredBuffer<uint4> draws_out;

groupshared uint group_sums[kGroup];

// Whether any of the item's quad, with its grown edge, falls on the target.
bool on_screen(Item it) {
    Element e = elements[it.info.z];
    float2 lo = float2(kFar, kFar);
    float2 hi = -lo;
    for (uint k = 0; k < kCorners; ++k) {
        float2 corner = float2(float(k & 1u), float(k >> 1u));
        float2 c = clip_position(view, from_camera(view, e, float3(lerp(it.rect.xy, it.rect.zw, corner), 0.0))).xy;
        lo = min(lo, c);
        hi = max(hi, c);
    }
    float2 margin = kCullMarginPixels * 2.0 / view.screen.zw;
    return all(hi >= -1.0 - margin) && all(lo <= 1.0 + margin);
}

// Inclusive sums over the workgroup's values in group_sums.
void scan_group(uint local) {
    for (uint stride = 1; stride < kGroup; stride <<= 1) {
        uint add = 0;
        if (local >= stride) add = group_sums[local - stride];
        GroupMemoryBarrierWithGroupSync();
        group_sums[local] += add;
        GroupMemoryBarrierWithGroupSync();
    }
}

// Each draw-order position: whether its item shows, and how many show in its workgroup.
[shader("compute")]
[numthreads(256, 1, 1)]
void scene_cull(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint3 group : SV_GroupID) {
    uint on = 0;
    if (id.x < counts.items) {
        if (on_screen(items[order[id.x]])) on = 1;
        visible_out[id.x] = on;
    }
    group_sums[local.x] = on;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = kGroup / 2; stride > 0; stride >>= 1) {
        if (local.x < stride) group_sums[local.x] += group_sums[local.x + stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (local.x == 0) block_counts_out[group.x] = group_sums[0];
}

// One workgroup: how many show before each workgroup's positions, and after them all.
[shader("compute")]
[numthreads(256, 1, 1)]
void scene_scan(uint3 local : SV_GroupThreadID) {
    uint blocks = (counts.items + kGroup - 1) / kGroup;
    uint carry = 0;
    for (uint base = 0; base < blocks; base += kGroup) {
        uint i = base + local.x;
        uint count = 0;
        if (i < blocks) count = block_counts[i];
        group_sums[local.x] = count;
        GroupMemoryBarrierWithGroupSync();
        scan_group(local.x);
        if (i < blocks) block_offsets_out[i] = carry + group_sums[local.x] - count;
        carry += group_sums[kGroup - 1];
        GroupMemoryBarrierWithGroupSync();
    }
    if (local.x == 0) block_offsets_out[blocks] = carry;
}

// Each shown item to its place among the shown ones, in draw order; each position learns how many show before it.
[shader("compute")]
[numthreads(256, 1, 1)]
void scene_compact(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint3 group : SV_GroupID) {
    uint on = 0;
    if (id.x < counts.items) on = visible[id.x];
    group_sums[local.x] = on;
    GroupMemoryBarrierWithGroupSync();
    scan_group(local.x);
    if (id.x < counts.items) {
        uint at = block_offsets[group.x] + group_sums[local.x] - on;
        prefix_out[id.x] = at;
        if (on != 0) compacted_out[at] = order[id.x];
    }
}

uint shown_before(uint position) {
    if (position < counts.items) return prefix[position];
    return block_offsets[(counts.items + kGroup - 1) / kGroup];
}

// Each segment's draw: an item's quads for each shown item in its draw-order range, from its place among the shown.
[shader("compute")]
[numthreads(64, 1, 1)]
void scene_draws(uint3 id : SV_DispatchThreadID) {
    if (id.x >= counts.segments) return;
    uint2 range = segments[id.x];
    uint first = shown_before(range.x);
    draws_out[id.x] = uint4(kItemVertices, shown_before(range.y) - first, 0u, first);
}
