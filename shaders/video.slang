// A node's video on an iPad: from HEVC's planes to the pixels of the entity's picture, in the squares that the video has news of.

struct Video {
    // The picture's pixels, and those of the video's plane of colour differences.
    float2 size;
    float2 chroma_size;
    // What the video's matrix gives red and blue in brightness.
    float kr;
    float kb;
    uint alpha;
    uint pad;
};

ConstantBuffer<Video> video;
// x, y, width and height of each.
StructuredBuffer<uint4> squares;
Texture2D<float> luma;
Texture2D<float2> chroma;
Texture2D<float> alphas;
SamplerState between;

// Two triangles as a strip, in Metal's clip space.
[shader("vertex")]
float4 video_vertex(uint corner : SV_VertexID, uint index : SV_InstanceID) : SV_Position {
    uint4 area = squares[index];
    float2 at = float2(area.xy) + float2(area.zw) * float2(float(corner & 1u), float(corner >> 1u));
    return float4(at / video.size * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float3 light(float3 srgb) { return select(srgb <= 0.04045, srgb / 12.92, pow((srgb + 0.055) / 1.055, 2.4)); }

// Limited-range Y'CbCr of colours that are premultiplied in linear light, which compression may leave above their alpha.
[shader("fragment")]
float4 video_fragment(float4 position : SV_Position) : SV_Target {
    int3 at = int3(int2(position.xy), 0);
    // HEVC's colour differences lie on every other column and between two rows.
    float2 chroma_at = (position.xy / 2.0 + float2(0.25, 0.0)) / video.chroma_size;
    float y = (luma.Load(at) * 255.0 - 16.0) / 219.0;
    float2 c = (chroma.SampleLevel(between, chroma_at, 0.0) * 255.0 - 128.0) / 224.0;
    float r = y + 2.0 * (1.0 - video.kr) * c.y;
    float b = y + 2.0 * (1.0 - video.kb) * c.x;
    float g = (y - video.kr * r - video.kb * b) / (1.0 - video.kr - video.kb);
    float a = 1.0;
    if (video.alpha != 0) a = alphas.Load(at);
    return float4(min(light(saturate(float3(r, g, b))), float3(a, a, a)), a);
}
