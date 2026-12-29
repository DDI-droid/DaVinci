// Test shader: an entity's bounds with a pattern, and in it a rectangle of another colour and a white one.
import davinci;

struct Spot {
    float4 ground;
    float4 rect;
    float4 colour;
    float4 mark;
};

ConstantBuffer<View> view;
StructuredBuffer<Element> entity;
StructuredBuffer<Spot> spot;

struct Varyings {
    float4 position : SV_Position;
    float2 local : TEXCOORD0;
};

[shader("vertex")]
Varyings spot_vertex(uint vertex : SV_VertexID) {
    Element e = entity[0];
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    Varyings o;
    o.local = lerp(e.bmin.xy, e.bmax.xy, corner);
    o.position = clip_position(view, from_camera(view, e, float3(o.local, 0.0)));
    return o;
}

// Another look for the same entity: its ground without the pattern.
[shader("fragment")]
float4 flat_fragment(Varyings i) : SV_Target { return spot[0].ground; }

[shader("fragment")]
float4 spot_fragment(Varyings i) : SV_Target {
    Spot s = spot[0];
    if (all(i.local >= s.rect.xy) && all(i.local < s.rect.zw)) return s.colour;
    if (all(i.local >= s.mark.xy) && all(i.local < s.mark.zw)) return 1.0;
    float light = 0.5 + 0.5 * frac((i.local.x + 2.0 * i.local.y) / 40.0);
    return float4(s.ground.rgb * light, s.ground.a);
}
