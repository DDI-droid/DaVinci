// Video on an iPad, from its planes to the pixels of the entity's picture: a node's, in the squares that it has news of, or a file's.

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

// A file's picture as its entity shows it.
struct Upright {
    // The place in the file's picture, from that in the upright one and 1.
    float4 x;
    float4 y;
    // The board's linear colours, from the file's.
    float4 red;
    float4 green;
    float4 blue;
    // How many of the file's pixels one stands for in a row, as the picture is shown small.
    uint side;
    uint pad0;
    uint pad1;
    uint pad2;
};

ConstantBuffer<Video> video;
ConstantBuffer<Upright> upright;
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

// The light of limited-range Y'CbCr at a place in the video's picture.
float3 light_at(float2 place) {
    // The colour differences lie on every other column and between two rows.
    float2 chroma_at = (place / 2.0 + float2(0.25, 0.0)) / video.chroma_size;
    float y = (luma.Load(int3(int2(place), 0)) * 255.0 - 16.0) / 219.0;
    float2 c = (chroma.SampleLevel(between, chroma_at, 0.0) * 255.0 - 128.0) / 224.0;
    float r = y + 2.0 * (1.0 - video.kr) * c.y;
    float b = y + 2.0 * (1.0 - video.kb) * c.x;
    float g = (y - video.kr * r - video.kb * b) / (1.0 - video.kr - video.kb);
    return light(saturate(float3(r, g, b)));
}

// A node's colours are the board's and premultiplied in linear light, which compression may leave above their alpha.
[shader("fragment")]
float4 video_fragment(float4 position : SV_Position) : SV_Target {
    float a = 1.0;
    if (video.alpha != 0) a = alphas.Load(int3(int2(position.xy), 0));
    return float4(min(light_at(position.xy), float3(a, a, a)), a);
}

[shader("fragment")]
float4 upright_fragment(float4 position : SV_Position) : SV_Target {
    float3 colour = float3(0.0, 0.0, 0.0);
    for (uint y = 0; y < upright.side; ++y)
        for (uint x = 0; x < upright.side; ++x) {
            float3 shown = float3(floor(position.xy) + (float2(float(x), float(y)) + 0.5) / float(upright.side), 1.0);
            colour += light_at(float2(dot(upright.x.xyz, shown), dot(upright.y.xyz, shown)));
        }
    colour /= float(upright.side * upright.side);
    return float4(dot(upright.red.xyz, colour), dot(upright.green.xyz, colour), dot(upright.blue.xyz, colour), 1.0);
}
