// The GPU scene's records as shaders read them; the C++ side is render/gpu_scene.hpp.
module scene_data;

// One quad, as Item lays it out.
public struct Item {
    public float4 rect;   // element-local x0, y0, x1, y1
    public float4 shape;  // shape coordinates at (x0, y0) and at (x1, y1)
    public float4 color;  // premultiplied, working space
    public uint4 info;    // kind, atlas texel offset, element record, unused
};

public struct SceneCounts {
    public uint items;
    public uint segments;
    public uint elements;
    public uint pad;
};

public static const uint kImage = 1;
public static const uint kCorners = 4;
// Each item draws a quad of two triangles per hb-gpu band, at most kMaxBands; render/ready_made.cpp matches
// kItemVertices, and render/cover.hpp the cover's layout in the atlas.
public static const uint kQuadVertices = 6;
public static const uint kMaxBands = 16;
public static const uint kItemVertices = kQuadVertices * kMaxBands;
public static const uint kStripTexels = kMaxBands / 2;
public static const uint kCoverTexels = kStripTexels + kMaxBands * kMaxBands * 2 / 64;
