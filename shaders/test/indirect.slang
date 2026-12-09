// Test shaders: a compute pass writes draw arguments that the next draw reads both as its indirect counts and as data.
import davinci;

ConstantBuffer<View> view;
StructuredBuffer<Element> element;
StructuredBuffer<float4> color;
RWStructuredBuffer<uint4> args_out;
StructuredBuffer<uint4> args;

struct Varyings {
    float4 position : SV_Position;
    nointerpolation float alpha : ALPHA;
};

[shader("compute")]
[numthreads(1, 1, 1)]
void write_args(uint3 id : SV_DispatchThreadID) {
    args_out[0] = uint4(4u, 1u, 0u, 0u);
}

[shader("vertex")]
Varyings args_vertex(uint vertex : SV_VertexID) {
    Element e = element[0];
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    float3 local = float3(lerp(e.bmin.xy, e.bmax.xy, corner), 0.0);
    Varyings o;
    o.position = clip_position(view, from_camera(view, e, local));
    o.alpha = float(args[0].y);
    return o;
}

[shader("fragment")]
float4 args_fragment(Varyings i) : SV_Target {
    return color[0] * i.alpha;
}
