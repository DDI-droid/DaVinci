#version 450
// Same scene as scene.cuh plus a fixed 32-step ALU loop as the stand-in game workload.
layout(push_constant) uniform PC { float t; } pc;
layout(location = 0) out vec4 o;
uint hash2(uint x, uint y) { uint h = x * 374761393u + y * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return h ^ (h >> 16); }
void main() {
  float t = pc.t;
  vec2 p = floor(gl_FragCoord.xy); float fx = p.x + 3.0 * t, fy = p.y + 1.5 * t;
  float r = 128.0 + 90.0 * sin(fx * 0.013 + 0.7 * sin(fy * 0.011));
  float g = 128.0 + 90.0 * sin(fy * 0.017 + t * 0.04) * cos(fx * 0.007);
  float b = 60.0 + float(hash2(uint(p.x + 2.0 * t) >> 3, uint(p.y + t) >> 3) & 63u) + 0.25 * r;
  float acc = 0.0; for (int i = 0; i < 32; ++i) acc += sin(acc + p.x * 0.001 * float(i) + p.y * 0.0007);
  o = vec4(r / 255.0, g / 255.0, clamp(b / 255.0 + acc * 1e-4, 0.0, 1.0), 1.0);
}
