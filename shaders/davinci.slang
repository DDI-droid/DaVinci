// What DaVinci binds from the world; the C++ side is davinci/render/world_data.hpp. Members are 16-byte aligned.
module davinci;

// The viewer drawn for. Board positions are doubles, split into a float and its remainder.
public struct View {
    public float4 camera_hi;  // xyz: the board point at the screen centre; w: zoom (screen points per board unit)
    public float4 camera_lo;  // xyz: the remainder of the camera; w: scale (pixels per screen point)
    public float4 screen;     // xy: screen size in points; zw: target size in pixels
    public float4 clip;       // xy: clip units per board unit; zw: unused
};

public struct Time {
    public uint2 step;        // the board step, low and high words
    public float seconds_hi;  // since the board's step 0, split like positions
    public float seconds_lo;
    public float step_rate;   // steps per second
    public float pad0;
    public float pad1;
    public float pad2;
};

// An element's world placement and local bounds.
public struct Element {
    public float4 pos_hi;     // xyz: world position; w: layer
    public float4 pos_lo;     // xyz: its remainder
    public float4 rot;        // quaternion
    public float4 scale;      // xyz
    public float4 bmin;       // local bounds
    public float4 bmax;
    public uint4 id;          // x, y: element id; z: screen-relative placement
};

public float3 rotate(float4 q, float3 v) {
    float3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

// A local point relative to the camera in board units; `precise` keeps the split sums' remainders far out.
public float3 from_camera(View v, Element e, float3 local) {
    if (e.id.z != 0) {
        float3 p = e.pos_hi.xyz + e.pos_lo.xyz + rotate(e.rot, local * e.scale.xyz);
        return float3((p.xy - v.screen.xy * 0.5) / v.camera_hi.w, p.z);
    }
    precise float3 hi = e.pos_hi.xyz - v.camera_hi.xyz;
    precise float3 lo = e.pos_lo.xyz - v.camera_lo.xyz;
    precise float3 offset = hi + lo;
    return offset + rotate(e.rot, local * e.scale.xyz);
}

public float4 clip_position(View v, float3 from_cam) {
    return float4(from_cam.xy * v.clip.xy, 0.0, 1.0);
}
