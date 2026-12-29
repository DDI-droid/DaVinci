// From a node's drawing to its surface's pixels: which squares changed, and copies of those the CPU asks for.

// The same as kSquare in davinci/lib/surface_stream.hpp.
static const uint kSquare = 64;
// What is found in a square, and which squares are asked for; node/src/stream/passes.hpp matches these.
static const uint kChanged = 1, kSeeThrough = 2;
static const uint kIfChanged = 0, kAlways = 1;

struct Layout {
    uint width;
    uint height;
    uint columns;
    // With no picture before this one, every square changed.
    uint first;
    // Whether what was drawn is on sRGB's curve already, as a program's pixels are.
    uint encoded;
};

ConstantBuffer<Layout> surface;
Texture2D<float4> drawn;
RWStructuredBuffer<uint> pixels;
RWStructuredBuffer<uint> found;
StructuredBuffer<uint> asked;
RWStructuredBuffer<uint> copied;

// Linear light to sRGB's curve; the colours stay premultiplied.
float3 encoded(float3 c) {
    c = saturate(c);
    return select(c <= 0.0031308, c * 12.92, 1.055 * pow(c, 1.0 / 2.4) - 0.055);
}

uint rgba8(float4 c) {
    uint4 v = uint4(saturate(c) * 255.0 + 0.5);
    return v.x | v.y << 8 | v.z << 16 | v.w << 24;
}

uint square_of(uint2 at) { return at.y / kSquare * surface.columns + at.x / kSquare; }

bool inside(uint2 at) { return at.x < surface.width && at.y < surface.height; }

[shader("compute")]
[numthreads(8, 8, 1)]
void take_drawing(uint3 id : SV_DispatchThreadID) {
    if (!inside(id.xy)) return;
    uint at = id.y * surface.width + id.x;
    float4 c = drawn[id.xy];
    uint now = rgba8(surface.encoded != 0 ? c : float4(encoded(c.rgb), c.a));
    uint news = 0;
    if (surface.first != 0 || pixels[at] != now) news = kChanged;
    if (news != 0) pixels[at] = now;
    if (now >> 24 != 255) news |= kSeeThrough;
    if (news != 0) InterlockedOr(found[square_of(id.xy)], news);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void copy_squares(uint3 id : SV_DispatchThreadID) {
    if (!inside(id.xy)) return;
    uint square = square_of(id.xy);
    bool wanted = asked[square] == kAlways || (asked[square] == kIfChanged && (found[square] & kChanged) != 0);
    uint at = id.y * surface.width + id.x;
    if (wanted) copied[at] = pixels[at];
}
