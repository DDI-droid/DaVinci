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
// Two triangles per hb-gpu band, at most kMaxBands; ready_made.cpp and cover.hpp match these.
public static const uint kQuadVertices = 6;
public static const uint kMaxBands = 16;
public static const uint kItemVertices = kQuadVertices * kMaxBands;
public static const uint kCoverTexels = kMaxBands / 2;
