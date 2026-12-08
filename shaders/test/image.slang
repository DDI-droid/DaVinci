// Test shaders: an element's bounds showing a texture, sampled from its top-left corner.
import davinci;

ConstantBuffer<View> view;
StructuredBuffer<Element> element;
Texture2D image;
SamplerState pixels;

struct Varyings {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

[shader("vertex")]
Varyings image_vertex(uint vertex : SV_VertexID) {
    Element e = element[0];
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    Varyings o;
    o.position = clip_position(view, from_camera(view, e, float3(lerp(e.bmin.xy, e.bmax.xy, corner), 0.0)));
    o.uv = corner;
    return o;
}

[shader("fragment")]
float4 image_fragment(Varyings i) : SV_Target {
    return image.Sample(pixels, i.uv);
}
