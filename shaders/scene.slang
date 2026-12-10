// The GPU scene: every item culled against the view, the visible ones compacted in draw order, then one indirect draw
// per segment through one pipeline that branches on kind. Outline coverage is HarfBuzz's GPU path (hb-gpu, the Slug
// method), included unchanged from the vendored HarfBuzz with its licence notice. The C++ side is render/gpu_scene.hpp,
// and render/ready_made.cpp binds these parameters.
import davinci;

// One quad, as Item lays it out.
struct Item {
    float4 rect;   // element-local x0, y0, x1, y1
    float4 shape;  // shape coordinates at (x0, y0) and at (x1, y1)
    float4 color;  // premultiplied, working space
    uint4 info;    // kind, atlas texel offset, element record, unused
};

struct SceneCounts {
    uint items;
    uint segments;
    uint elements;
    uint pad;
};

static const uint kImage = 1;
// Items one workgroup culls and compacts: [numthreads] below and kSceneGroup in render/ready_made.cpp match it.
static const uint kGroup = 256;
static const uint kQuadVertices = 4;
// Pixels an outline's quad grows by so its edge pixels are covered, and the margin culling keeps for that.
static const float kGrowPixels = 1.0;
static const float kCullMarginPixels = 2.0;
static const float kTiny = 1.0e-20;
static const float kFar = 3.0e38;

ConstantBuffer<View> view;
ConstantBuffer<SceneCounts> counts;
StructuredBuffer<Item> items;
StructuredBuffer<Element> elements;
StructuredBuffer<uint> order;
StructuredBuffer<uint2> segments;
StructuredBuffer<uint2> atlas;
Texture2D<float4> image;
SamplerState image_sampler;
RWStructuredBuffer<uint> visible_out;
StructuredBuffer<uint> visible;
RWStructuredBuffer<uint> block_counts_out;
StructuredBuffer<uint> block_counts;
RWStructuredBuffer<uint> block_offsets_out;
StructuredBuffer<uint> block_offsets;
RWStructuredBuffer<uint> prefix_out;
StructuredBuffer<uint> prefix;
RWStructuredBuffer<uint> compacted_out;
StructuredBuffer<uint> compacted;
RWStructuredBuffer<uint4> draws_out;

// hb-gpu reads its texels as int4; the atlas keeps each texel's four 16-bit values in two words.
struct HbAtlas {
    __subscript(int i)->int4 {
        get {
            uint2 t = atlas[i];
            return int4(asint(t.x << 16) >> 16, asint(t.x) >> 16, asint(t.y << 16) >> 16, asint(t.y) >> 16);
        }
    }
};
static const HbAtlas hb_gpu_atlas = {};

#include "hb-gpu-fragment.hlsl"
#include "hb-gpu-draw-fragment.hlsl"

groupshared uint group_sums[kGroup];

// Pixels per element-local unit along the element's x and y axes.
float2 pixels_per_unit(Element e) {
    float2 board_to_pixels = abs(view.clip.xy) * view.screen.zw * 0.5;
    float2 x_axis = rotate(e.rot, float3(e.scale.x, 0.0, 0.0)).xy * board_to_pixels;
    float2 y_axis = rotate(e.rot, float3(0.0, e.scale.y, 0.0)).xy * board_to_pixels;
    return float2(length(x_axis), length(y_axis));
}

// Whether any of the item's quad, with its grown edge, falls on the target.
bool on_screen(Item it) {
    Element e = elements[it.info.z];
    float2 lo = float2(kFar, kFar);
    float2 hi = -lo;
    for (uint k = 0; k < kQuadVertices; ++k) {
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

// Each segment's draw: a quad for each shown item in its draw-order range, from its place among the shown.
[shader("compute")]
[numthreads(64, 1, 1)]
void scene_draws(uint3 id : SV_DispatchThreadID) {
    if (id.x >= counts.segments) return;
    uint2 range = segments[id.x];
    uint first = shown_before(range.x);
    draws_out[id.x] = uint4(kQuadVertices, shown_before(range.y) - first, 0u, first);
}

struct SceneVaryings {
    float4 position : SV_Position;
    float2 shape : SHAPE;
    nointerpolation float4 color : COLOR;
    nointerpolation uint kind : KIND;
    nointerpolation uint atlas_at : ATLAS;
};

// The segment's draw starts at its first shown item, so the instance's own index is its place among the shown.
[shader("vertex")]
SceneVaryings scene_vertex(uint vertex : SV_VertexID, uint instance : SV_InstanceID, uint first : SV_StartInstanceLocation) {
    Item it = items[compacted[first + instance]];
    Element e = elements[it.info.z];
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    float2 outward = corner * 2.0 - 1.0;
    float grow_pixels = it.info.x == kImage ? 0.0 : kGrowPixels;
    float2 grow = outward * grow_pixels / max(pixels_per_unit(e), float2(kTiny, kTiny));
    float2 shape_per_unit = (it.shape.zw - it.shape.xy) / (it.rect.zw - it.rect.xy);
    SceneVaryings o;
    o.position = clip_position(view, from_camera(view, e, float3(lerp(it.rect.xy, it.rect.zw, corner) + grow, 0.0)));
    o.shape = lerp(it.shape.xy, it.shape.zw, corner) + grow * shape_per_unit;
    o.color = it.color;
    o.kind = it.info.x;
    o.atlas_at = it.info.y;
    return o;
}

// Kind is the same over a quad, so the branch keeps whole pixel quads together for hb-gpu's derivatives.
[shader("fragment")]
float4 scene_fragment(SceneVaryings v) : SV_Target {
    if (v.kind == kImage) return image.SampleLevel(image_sampler, v.shape, 0.0) * v.color;
    return v.color * hb_gpu_draw(v.shape, v.atlas_at);
}
