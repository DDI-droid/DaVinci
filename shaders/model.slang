// Draws a model's mesh, which core/src/lib/model_mesh.cpp made of its file: solid parts first, then see-through ones, seen straight on.
import davinci;

// Where the mesh says its materials and its vertices begin and how far it reaches along each axis, and how many words each of them takes.
static const uint kMaterialsAt = 10, kVerticesAt = 11, kReachAt = 12, kMaterialWords = 24, kVertexWords = 7;
static const uint kNoNormal = 0x80008000u;
// Which of a material's pictures, by the word its place begins at.
static const uint kBase = 12, kMetalRough = 16, kEmissive = 20;

// The viewer looks along z, which goes into the screen; the soft light comes from above and a little from the viewer.
static const float3 kToViewer = float3(0.0, 0.0, -1.0);
static const float3 kToLight = float3(0.0, -0.8, -0.6);
static const float kEven = 0.4, kSoft = 0.75, kSpread = 4.0;
// Smoother than this, the light's reflection would be smaller than a pixel.
static const float kSmoothest = 0.05;
// How much of the light that comes straight on anything but a metal reflects.
static const float kPlainReflection = 0.04;

// Linear sRGB to linear Display P3.
static const float3 kRed = float3(0.8224620, 0.1775380, 0.0);
static const float3 kGreen = float3(0.0331942, 0.9668058, 0.0);
static const float3 kBlue = float3(0.0170826, 0.0723974, 0.9105199);

ConstantBuffer<View> view;
StructuredBuffer<Element> element;
StructuredBuffer<uint> mesh;
Texture2D<float4> pictures;

struct Varyings {
    float4 position : SV_Position;
    float3 seen : SEEN;
    // Zero where the file has none.
    float3 normal : NORMAL;
    float2 uv : UV;
    nointerpolation uint material : MATERIAL;
};

float4 four(uint at) { return asfloat(uint4(mesh[at], mesh[at + 1], mesh[at + 2], mesh[at + 3])); }

float3 normal_of(uint coded) {
    if (coded == kNoNormal) return float3(0.0, 0.0, 0.0);
    float2 f = float2(int2(int(coded << 16) >> 16, int(coded) >> 16)) / 32767.0;
    float z = 1.0 - abs(f.x) - abs(f.y), under = max(-z, 0.0);
    return normalize(float3(f.x >= 0.0 ? f.x - under : f.x + under, f.y >= 0.0 ? f.y - under : f.y + under, z));
}

[shader("vertex")]
Varyings model_vertex(uint index : SV_VertexID) {
    Element e = element[0];
    uint at = mesh[kVerticesAt] + index * kVertexWords;
    float3 local = four(at).xyz;
    Varyings o;
    o.seen = from_camera(view, e, local);
    o.position = clip_position(view, o.seen);
    // Nearer is less; the box may already be another file's.
    float reach = length(four(kReachAt).xyz * e.scale.xyz);
    o.position.z = 0.5 + 0.499 * rotate(e.rot, local * e.scale.xyz).z / max(reach, 1.0e-20);
    o.normal = rotate(e.rot, normal_of(mesh[at + 3]) / e.scale.xyz);
    o.uv = asfloat(uint2(mesh[at + 4], mesh[at + 5]));
    o.material = mesh[at + 6];
    return o;
}

// A texel of the picture's copy at `at`, repeated past its edges.
float4 texel(int2 at, int2 size, int2 p) { return pictures.Load(int3(at + (p + size) % size, 0)); }

// The picture's colour there, white where there is none; from the copy with about a texel for each pixel, which model_look.cpp put beside it.
float4 picture(float4 place, float2 uv, float2 across, float2 down) {
    if (place.z == 0.0) return float4(1.0, 1.0, 1.0, 1.0);
    int2 size = int2(place.zw), at = int2(place.xy);
    float texels = max(length(across * place.zw), length(down * place.zw));
    int smallest = int(firstbithigh(uint(min(size.x, size.y))));
    int level = clamp(int(floor(log2(max(texels, 1.0)) + 0.5)), 0, smallest);
    if (level > 0) at += int2(size.x, size.y - (size.y >> (level - 1)));
    size = size >> level;
    float2 p = frac(uv) * float2(size) - 0.5;
    int2 low = int2(floor(p));
    float2 part = p - float2(low);
    float4 top = lerp(texel(at, size, low), texel(at, size, low + int2(1, 0)), part.x);
    float4 bottom = lerp(texel(at, size, low + int2(0, 1)), texel(at, size, low + int2(1, 1)), part.x);
    return lerp(top, bottom, part.y);
}

// How bright it is in a direction, as a surface this rough sees it.
float light(float3 towards, float rough) {
    float away = 0.5 - 0.5 * dot(towards, kToLight);
    return kEven + kSoft * rough / (rough * rough + kSpread * away);
}

// The surface's colour in the light and its opacity, not multiplied yet.
float4 lit(Varyings v) {
    uint at = mesh[kMaterialsAt] + v.material * kMaterialWords;
    float2 across = ddx(v.uv), down = ddy(v.uv);
    float4 base = four(at) * picture(four(at + kBase), v.uv, across, down);
    float4 glow = four(at + 4), surface = four(at + 8);
    float4 metal_rough = picture(four(at + kMetalRough), v.uv, across, down);
    float metal = saturate(surface.x * metal_rough.b), rough = clamp(surface.y * metal_rough.g, kSmoothest, 1.0);

    // Both sides are drawn, each with its normal on the viewer's side.
    float3 facet = normalize(cross(ddx(v.seen), ddy(v.seen)));
    facet = facet.z > 0.0 ? -facet : facet;
    float3 n = dot(v.normal, v.normal) > 0.0 ? normalize(v.normal) : facet;
    n = dot(n, facet) < 0.0 ? -n : n;

    float3 straight = lerp(float3(kPlainReflection, kPlainReflection, kPlainReflection), base.rgb, metal);
    float edge = 1.0 - saturate(dot(n, kToViewer)), edge2 = edge * edge;
    float3 reflected = straight + (max(float3(1.0 - rough, 1.0 - rough, 1.0 - rough), straight) - straight) * (edge2 * edge2 * edge);
    float3 c = base.rgb * (1.0 - metal) * (1.0 - reflected) * light(n, 1.0) + reflected * light(reflect(-kToViewer, n), rough);
    c += glow.rgb * picture(four(at + kEmissive), v.uv, across, down).rgb;
    return float4(saturate(float3(dot(kRed, c), dot(kGreen, c), dot(kBlue, c))), base.a);
}

[shader("fragment")]
float4 solid_fragment(Varyings v) : SV_Target {
    return float4(lit(v).rgb, 1.0);
}

[shader("fragment")]
float4 see_through_fragment(Varyings v) : SV_Target {
    float4 c = lit(v);
    float cutoff = asfloat(mesh[mesh[kMaterialsAt] + v.material * kMaterialWords + 7]);
    if (c.a < cutoff || c.a <= 0.0) discard;
    float opacity = cutoff < 0.0 ? saturate(c.a) : 1.0;
    return float4(c.rgb * opacity, opacity);
}
