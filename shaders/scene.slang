// The GPU scene's draw: each segment's shown items as quads through one pipeline that branches on kind. Outline coverage
// is HarfBuzz's GPU path (hb-gpu, the Slug method), included unchanged from the vendored HarfBuzz with its licence
// notice. scene_cull.slang culls and compacts first; render/ready_made.cpp binds these parameters.
import davinci;
import scene_data;

// Pixels an outline's quad grows by so its edge pixels are covered.
static const float kGrowPixels = 1.0;
static const float kTiny = 1.0e-20;

ConstantBuffer<View> view;
StructuredBuffer<Item> items;
StructuredBuffer<Element> elements;
StructuredBuffer<uint> compacted;
StructuredBuffer<uint2> atlas;
Texture2D<float4> image;
SamplerState image_sampler;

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

// Pixels per element-local unit along the element's x and y axes.
float2 pixels_per_unit(Element e) {
    float2 board_to_pixels = abs(view.clip.xy) * view.screen.zw * 0.5;
    float2 x_axis = rotate(e.rot, float3(e.scale.x, 0.0, 0.0)).xy * board_to_pixels;
    float2 y_axis = rotate(e.rot, float3(0.0, e.scale.y, 0.0)).xy * board_to_pixels;
    return float2(length(x_axis), length(y_axis));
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
