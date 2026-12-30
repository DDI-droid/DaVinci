// Test shaders: cards with a depth, one that shows only where it has drawn one, and one that shows what its compute pass wrote.
import davinci;

ConstantBuffer<View> view;
StructuredBuffer<Element> element;
StructuredBuffer<float4> color;
RWStructuredBuffer<float4> kept_out;
StructuredBuffer<float4> kept;
Texture2D<float> card_depth;

static const float kHalf = 8.0;

struct Varyings {
    float4 position : SV_Position;
};

[shader("vertex")]
Varyings card_vertex(uint vertex : SV_VertexID) {
    Element e = element[0];
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    Varyings o;
    o.position = clip_position(view, from_camera(view, e, float3(lerp(-kHalf, kHalf, corner), 0.0)));
    o.position.z = 0.5;
    return o;
}

[shader("fragment")]
float4 color_fragment(Varyings i) : SV_Target {
    return color[0];
}

[shader("fragment")]
float4 seen_fragment(Varyings i) : SV_Target {
    if (card_depth.Load(int3(int2(i.position.xy), 0)) == 1.0) discard;
    return color[0];
}

[shader("compute")]
[numthreads(1, 1, 1)]
void keep_color(uint3 id : SV_DispatchThreadID) {
    kept_out[0] = color[0];
}

[shader("fragment")]
float4 kept_fragment(Varyings i) : SV_Target {
    return kept[0];
}
