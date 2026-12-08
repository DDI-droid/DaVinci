// Test shaders: an element's bounds filled with one premultiplied colour, and a compute pass writing a buffer.
import davinci;

ConstantBuffer<View> view;
StructuredBuffer<Element> element;
StructuredBuffer<float4> color;
RWStructuredBuffer<uint> counter;

struct Varyings {
    float4 position : SV_Position;
};

[shader("vertex")]
Varyings bounds_vertex(uint vertex : SV_VertexID) {
    Element e = element[0];
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    float3 local = float3(lerp(e.bmin.xy, e.bmax.xy, corner), 0.0);
    Varyings o;
    o.position = clip_position(view, from_camera(view, e, local));
    return o;
}

[shader("fragment")]
float4 solid_fragment(Varyings i) : SV_Target {
    return color[0];
}

[shader("compute")]
[numthreads(64, 1, 1)]
void count_compute(uint3 id : SV_DispatchThreadID) {
    InterlockedAdd(counter[0], 1u);
}
