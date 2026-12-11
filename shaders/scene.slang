// The GPU scene's draw: each segment's shown items as quads through one pipeline that branches on kind. Outline coverage
// is HarfBuzz's GPU path (hb-gpu, the Slug method), included unchanged from the vendored HarfBuzz with its licence
// notice. scene_cull.slang culls and compacts first; render/ready_made.cpp binds these parameters.
import davinci;
import scene_data;

// How tightly an outline item is drawn. 1: a quad per hb-gpu band over the x range its curves reach (render/cover.hpp);
// 0: the item's whole box, the reference 1 matches pixel for pixel; 2: also cells wholly outside or inside the shape
// skip the curves, measured but not yet exact (shaders/test/scene_cells.slang).
#ifndef DV_SCENE_COVER
#define DV_SCENE_COVER 1
#endif

// Pixels an outline's box grows by so its edge pixels are covered.
static const float kGrowPixels = 1.0;
static const float kTiny = 1.0e-20;
// How far coverage reaches from a curve, with hb-gpu's extra samples: under one of its pixels.
static const float kReachPixels = 1.0;
// Bands narrower than this many reaches draw the item whole, so a band's neighbours hold every curve that reaches it.
static const float kMinBandReaches = 2.0;
// How far a band's quad reaches past its rows, for pixels whose band the fragment works out to be this one.
static const float kSeamPixels = 0.25;
static const uint kAllBands = 0xFFFFFFFFu;
static const uint kOutside = 0u, kInside = 1u;
// A quad's two triangles, as corner bits.
static const uint kQuadCorner[kQuadVertices] = { 0u, 1u, 2u, 2u, 1u, 3u };
// A quad that covers no pixel.
static const float4 kNoQuad = float4(0.0, 0.0, 0.0, 0.0);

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

// Pixels per element-local unit along the element's x and y axes.
float2 pixels_per_unit(Element e) {
    float2 board_to_pixels = abs(view.clip.xy) * view.screen.zw * 0.5;
    float2 x_axis = rotate(e.rot, float3(e.scale.x, 0.0, 0.0)).xy * board_to_pixels;
    float2 y_axis = rotate(e.rot, float3(0.0, e.scale.y, 0.0)).xy * board_to_pixels;
    return float2(length(x_axis), length(y_axis));
}

// Where an element-local point lands on the target, in pixels from its top left, as the rasteriser places it.
float2 target_pixel(Element e, float2 local) {
    float2 c = from_camera(view, e, float3(local, 0.0)).xy * abs(view.clip.xy);
    return (c + 1.0) * 0.5 * view.screen.zw;
}

struct SceneVaryings {
    float4 position : SV_Position;
    float2 texcoord : TEXCOORD;
    nointerpolation float4 color : COLOR;
    nointerpolation uint kind : KIND;
    nointerpolation uint atlas_at : ATLAS;
    // The band whose pixels this quad draws, or all of them.
    nointerpolation uint band : BAND;
    // Shape coordinates from the target pixel: at pixel `origin.xy` they are `origin.zw`, and per pixel along x and y
    // they change by `per_pixel.xy` and `per_pixel.zw`, the same for every quad of the item.
    nointerpolation float4 origin : ORIGIN;
    nointerpolation float4 per_pixel : PER_PIXEL;
    // hb-gpu's band scale and offset, and its vertical and horizontal band counts.
    nointerpolation float4 bands : BANDS;
    nointerpolation uint2 band_counts : BAND_COUNTS;
};

struct HbHeader {
    float4 ext;
    uint hbands, vbands;
};

HbHeader hb_header(uint at) {
    HbHeader h;
    h.ext = float4(hb_gpu_fetch(int(at))) * HB_GPU_INV_UNITS;
    int4 counts = hb_gpu_fetch(int(at) + 1);
    h.hbands = uint(counts.r);
    h.vbands = uint(counts.g);
    return h;
}

// The x range, in shape coordinates, that pixels of band b with any coverage lie in; empty when x > y.
float2 strip_range(uint at, uint b) {
    int4 t = hb_gpu_fetch(int(at) - int(kCoverTexels) + int(b / 2u));
    int2 x = t.rg;
    if ((b & 1u) != 0u) x = t.ba;
    return float2(x) * HB_GPU_INV_UNITS;
}

uint cell_class(uint at, uint2 cell) {
    uint bit = (cell.y * kMaxBands + cell.x) * 2u;
    uint2 t = atlas[at - kCoverTexels + kStripTexels + bit / 64u];
    uint word = (bit & 32u) != 0u ? t.y : t.x;
    return (word >> (bit & 31u)) & 3u;
}

// Band b's quad in element units: its rows of the shape and a seam either side, over the x range its pixels need with a
// reach either side, inside the item's grown box; the outer bands run to the box's edge.
float4 band_quad(Item it, HbHeader h, uint b, float4 box, float reach, float seam) {
    float2 unit_per_shape = (it.rect.zw - it.rect.xy) / (it.shape.zw - it.shape.xy);
    float2 reach_shape = reach / abs(unit_per_shape);
    float seam_shape = seam / abs(unit_per_shape.y);
    float2 box_a = it.shape.xy + (box.xy - it.rect.xy) / unit_per_shape;
    float2 box_b = it.shape.xy + (box.zw - it.rect.xy) / unit_per_shape;
    float2 box_lo = min(box_a, box_b), box_hi = max(box_a, box_b);
    float band_height = (h.ext.w - h.ext.y) / float(h.hbands);
    float2 x = strip_range(it.info.y, b);
    float lo_y = b == 0u ? box_lo.y : h.ext.y + float(b) * band_height - seam_shape;
    float hi_y = b + 1u == h.hbands ? box_hi.y : h.ext.y + float(b + 1u) * band_height + seam_shape;
    float2 lo = max(float2(x.x - reach_shape.x, lo_y), box_lo);
    float2 hi = min(float2(x.y + reach_shape.x, hi_y), box_hi);
    if (any(lo >= hi)) return kNoQuad;
    float2 a = it.rect.xy + (lo - it.shape.xy) * unit_per_shape;
    float2 c = it.rect.xy + (hi - it.shape.xy) * unit_per_shape;
    return float4(min(a, c), max(a, c));
}

// Vertex `vertex % kQuadVertices` of the item's quad `vertex / kQuadVertices`: one per band, or the whole box.
[shader("vertex")]
SceneVaryings scene_vertex(uint vertex : SV_VertexID, uint instance : SV_InstanceID, uint first : SV_StartInstanceLocation) {
    Item it = items[compacted[first + instance]];
    Element e = elements[it.info.z];
    uint quad = vertex / kQuadVertices;
    uint bits = kQuadCorner[vertex % kQuadVertices];
    float2 corner = float2(float(bits & 1u), float(bits >> 1u));
    float2 ppu = max(pixels_per_unit(e), float2(kTiny, kTiny));
    bool outline = it.info.x != kImage;
    float2 grow = float2(0.0, 0.0);
    if (outline) grow = kGrowPixels / ppu;
    float4 box = float4(it.rect.xy - grow, it.rect.zw + grow);
    float4 r = kNoQuad;
    if (quad == 0u) r = box;

    SceneVaryings o;
    o.color = it.color;
    o.kind = it.info.x;
    o.atlas_at = it.info.y;
    o.band = kAllBands;
    o.texcoord = lerp(it.shape.xy, it.shape.zw, corner);
    o.bands = float4(0.0, 0.0, 0.0, 0.0);
    o.band_counts = uint2(1u, 1u);
    float2 p0 = target_pixel(e, it.rect.xy);
    float2 px = target_pixel(e, float2(it.rect.z, it.rect.y)) - p0;
    float2 py = target_pixel(e, float2(it.rect.x, it.rect.w)) - p0;
    float det = px.x * py.y - px.y * py.x;
    float2 span = (it.shape.zw - it.shape.xy) / (abs(det) > kTiny ? det : kTiny);
    o.origin = float4(p0, it.shape.xy);
    o.per_pixel = float4(span.x * py.y, -span.y * px.y, -span.x * py.x, span.y * px.x);
    if (outline) {
        HbHeader h = hb_header(it.info.y);
        float2 ext_size = max(h.ext.zw - h.ext.xy, float2(1.0 / 65536.0, 1.0 / 65536.0));
        float2 scale = float2(float(h.vbands), float(h.hbands)) / ext_size;
        o.bands = float4(scale, -h.ext.xy * scale);
        o.band_counts = uint2(h.vbands, h.hbands);
#if DV_SCENE_COVER >= 1
        float reach = kReachPixels / min(ppu.x, ppu.y), seam = kSeamPixels / min(ppu.x, ppu.y);
        float band_units = abs((h.ext.w - h.ext.y) / float(h.hbands) * (it.rect.w - it.rect.y) / (it.shape.w - it.shape.y));
        if (band_units >= kMinBandReaches * reach) {
            r = kNoQuad;
            if (quad < h.hbands) r = band_quad(it, h, quad, box, reach, seam);
            o.band = quad;
        }
#endif
    }
    o.position = clip_position(view, from_camera(view, e, float3(lerp(r.xy, r.zw, corner), 0.0)));
    return o;
}

// hb_gpu_draw's coverage with its derivatives taken by the caller, before any pixel of the quad may leave early.
float outline_coverage(float2 s, uint at, float2 ems_per_pixel) {
    float2 pixels_per_em = 1.0 / ems_per_pixel;
    float c = _hb_gpu_slug_single(s, pixels_per_em, at);
    int4 header1 = hb_gpu_fetch(int(at) + 1);
    float ppem = min(float(header1.b), float(header1.a)) / max(ems_per_pixel.x, ems_per_pixel.y);
    if (ppem < 16.0) {
        float2 d = (1.0 / pixels_per_em) * (1.0 / 3.0);
        float msaa = 0.25 * (_hb_gpu_slug_single(s + float2(-d.x, -d.y), pixels_per_em, at) +
                             _hb_gpu_slug_single(s + float2(d.x, -d.y), pixels_per_em, at) +
                             _hb_gpu_slug_single(s + float2(-d.x, d.y), pixels_per_em, at) +
                             _hb_gpu_slug_single(s + float2(d.x, d.y), pixels_per_em, at));
        c = lerp(c, msaa, smoothstep(16.0, 8.0, ppem));
    }
    return c;
}

// Kind is the same over a quad, so the branch keeps whole pixel quads together for the derivatives. Shape coordinates
// come from the pixel, so every quad of an item, and the reference, evaluates a pixel at exactly the same point.
[shader("fragment")]
float4 scene_fragment(SceneVaryings v) : SV_Target {
    if (v.kind == kImage) return image.SampleLevel(image_sampler, v.texcoord, 0.0) * v.color;
    float2 from_origin = v.position.xy - v.origin.xy;
    float2 s = v.origin.zw + v.per_pixel.xy * from_origin.x + v.per_pixel.zw * from_origin.y;
    float2 ems_per_pixel = fwidth(s);
    uint2 cell = uint2(clamp(int2(s * v.bands.xy + v.bands.zw), int2(0, 0), int2(v.band_counts) - 1));
    if (v.band != kAllBands && cell.y != v.band) return float4(0.0, 0.0, 0.0, 0.0);
#if DV_SCENE_COVER >= 2
    if (all(ems_per_pixel * kReachPixels * v.bands.xy <= float2(1.0, 1.0))) {
        uint c = cell_class(v.atlas_at, cell);
        if (c == kOutside) return float4(0.0, 0.0, 0.0, 0.0);
        if (c == kInside) return v.color;
    }
#endif
    return v.color * outline_coverage(s, v.atlas_at, ems_per_pixel);
}
