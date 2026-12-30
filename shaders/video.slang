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
    // How its signal stands for light: 0 as sRGB's, 1 as HLG's, 2 as PQ's.
    uint curve;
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

// R'G'B' of the limited-range Y'CbCr at a place in the video's picture, where a texture's 1 stands for so many steps of 8 bits.
float3 signal_at(float2 place, float steps) {
    // The colour differences lie on every other column and between two rows.
    float2 chroma_at = (place / 2.0 + float2(0.25, 0.0)) / video.chroma_size;
    float y = (luma.Load(int3(int2(place), 0)) * steps - 16.0) / 219.0;
    float2 c = (chroma.SampleLevel(between, chroma_at, 0.0) * steps - 128.0) / 224.0;
    float r = y + 2.0 * (1.0 - video.kr) * c.y;
    float b = y + 2.0 * (1.0 - video.kb) * c.x;
    float g = (y - video.kr * r - video.kb * b) / (1.0 - video.kr - video.kb);
    return saturate(float3(r, g, b));
}

// PQ's light in nits, by Rec. ITU-R BT.2100, table 4.
float3 pq_light(float3 signal) {
    float3 p = pow(signal, 1.0 / 78.84375);
    return 10000.0 * pow(max(p - 0.8359375, 0.0) / (18.8515625 - 18.6875 * p), 1.0 / 0.1593017578125);
}

float pq_signal(float nits) {
    float p = pow(nits / 10000.0, 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);
}

// HLG's, by table 5 there, on a display of 1000 nits.
float3 hlg_light(float3 signal) {
    float3 scene = select(signal <= 0.5, signal * signal / 3.0, (exp((signal - 0.55991073) / 0.17883277) + 0.28466892) / 12.0);
    return 1000.0 * pow(dot(scene, float3(0.2627, 0.6780, 0.0593)), 0.2) * scene;
}

// HDR's light in the board's, whose white has the 203 nits of Report ITU-R BT.2408: the strongest colour is rolled off from 1000 by Report ITU-R BT.2390, and the others with it.
float3 white_is_one(float3 nits) {
    float most = pq_signal(1000.0), white = pq_signal(203.0) / most, knee = 1.5 * white - 0.5;
    float strongest = max(max(nits.x, nits.y), max(nits.z, 0.0001)), shown = strongest;
    float at = min(pq_signal(strongest) / most, 1.0);
    if (at > knee) {
        float t = (at - knee) / (1.0 - knee), t2 = t * t, t3 = t2 * t;
        float rolled = (2.0 * t3 - 3.0 * t2 + 1.0) * knee + (t3 - 2.0 * t2 + t) * (1.0 - knee) + (3.0 * t2 - 2.0 * t3) * white;
        shown = pq_light(float3(rolled * most, 0.0, 0.0)).x;
    }
    return nits * (shown / strongest / 203.0);
}

float3 file_light_at(float2 place) {
    if (upright.curve == 0) return light(signal_at(place, 255.0));
    // Ten bits stand at the top of sixteen.
    float3 signal = signal_at(place, 65535.0 / 256.0);
    return white_is_one(upright.curve == 1 ? hlg_light(signal) : pq_light(signal));
}

// A node's colours are the board's and premultiplied in linear light, which compression may leave above their alpha.
[shader("fragment")]
float4 video_fragment(float4 position : SV_Position) : SV_Target {
    float a = 1.0;
    if (video.alpha != 0) a = alphas.Load(int3(int2(position.xy), 0));
    return float4(min(light(signal_at(position.xy, 255.0)), float3(a, a, a)), a);
}

[shader("fragment")]
float4 upright_fragment(float4 position : SV_Position) : SV_Target {
    float3 colour = float3(0.0, 0.0, 0.0);
    for (uint y = 0; y < upright.side; ++y)
        for (uint x = 0; x < upright.side; ++x) {
            float3 shown = float3(floor(position.xy) + (float2(float(x), float(y)) + 0.5) / float(upright.side), 1.0);
            colour += file_light_at(float2(dot(upright.x.xyz, shown), dot(upright.y.xyz, shown)));
        }
    colour /= float(upright.side * upright.side);
    return float4(dot(upright.red.xyz, colour), dot(upright.green.xyz, colour), dot(upright.blue.xyz, colour), 1.0);
}
