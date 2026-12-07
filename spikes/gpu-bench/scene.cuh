#pragma once
// Synthetic moving content and colour conversion kernels shared by the probes.
#include <cstdint>
#include <cuda_runtime.h>

__device__ __forceinline__ uint32_t hash2(uint32_t x, uint32_t y) {
    uint32_t h = x * 374761393u + y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

// Scrolling plasma + scrolling 8x8 block noise + a moving box: every pixel changes every frame.
__device__ __forceinline__ void scenePixel(int x, int y, int t, int w, int h, float& r, float& g, float& b) {
    float fx = x + 3.0f * t, fy = y + 1.5f * t;
    r = 128.f + 90.f * __sinf(fx * 0.013f + 0.7f * __sinf(fy * 0.011f));
    g = 128.f + 90.f * __sinf(fy * 0.017f + t * 0.04f) * __cosf(fx * 0.007f);
    b = 60.f + (hash2((x + 2 * t) >> 3, (y + t) >> 3) & 63) + 0.25f * r;
    int bx = (t * 7) % (w - 256), by = (t * 4) % (h - 256);
    if (x >= bx && x < bx + 256 && y >= by && y < by + 256) { r = 255.f - r; g = 40.f; }
}

__device__ __forceinline__ uint8_t sat(float v) { return (uint8_t)fminf(fmaxf(v, 0.f), 255.f); }

// RGBA bytes in memory = NV_ENC_BUFFER_FORMAT_ABGR.
__global__ void genRGBA(uint8_t* dst, size_t pitch, int w, int h, int t) {
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    float r, g, b;
    scenePixel(x, y, t, w, h, r, g, b);
    *reinterpret_cast<uchar4*>(dst + y * pitch + x * 4) = make_uchar4(sat(r), sat(g), sat(b), 255);
}

// BT.709 limited range, one thread per 2x2 block.
__device__ __forceinline__ void rgbToYuv(float r, float g, float b, float& y, float& u, float& v) {
    y = 16.f + 0.1826f * r + 0.6142f * g + 0.0620f * b;
    u = 128.f - 0.1006f * r - 0.3386f * g + 0.4392f * b;
    v = 128.f + 0.4392f * r - 0.3989f * g - 0.0403f * b;
}

__global__ void genNV12(uint8_t* dst, size_t pitch, int w, int h, int t) {
    int x = 2 * (blockIdx.x * blockDim.x + threadIdx.x), y = 2 * (blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= w || y >= h) return;
    float su = 0.f, sv = 0.f;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx) {
            float r, g, b, Y, U, V;
            scenePixel(x + dx, y + dy, t, w, h, r, g, b);
            rgbToYuv(r, g, b, Y, U, V);
            dst[(y + dy) * pitch + x + dx] = sat(Y);
            su += U; sv += V;
        }
    uint8_t* uv = dst + (size_t)h * pitch + (y / 2) * pitch + x;
    uv[0] = sat(su * 0.25f); uv[1] = sat(sv * 0.25f);
}

// Our own RGBA -> NV12 from a CUDA surface (mapped GL/Vulkan image) or linear RGBA.
__global__ void rgbaSurfToNV12(cudaSurfaceObject_t src, uint8_t* dst, size_t pitch, int w, int h, bool flipY) {
    int x = 2 * (blockIdx.x * blockDim.x + threadIdx.x), y = 2 * (blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= w || y >= h) return;
    float su = 0.f, sv = 0.f;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx) {
            int sy = flipY ? h - 1 - (y + dy) : y + dy;
            uchar4 p = surf2Dread<uchar4>(src, (x + dx) * 4, sy);
            float Y, U, V;
            rgbToYuv(p.x, p.y, p.z, Y, U, V);
            dst[(y + dy) * pitch + x + dx] = sat(Y);
            su += U; sv += V;
        }
    uint8_t* uv = dst + (size_t)h * pitch + (y / 2) * pitch + x;
    uv[0] = sat(su * 0.25f); uv[1] = sat(sv * 0.25f);
}

__global__ void rgbaLinearToNV12(const uint8_t* src, size_t srcPitch, uint8_t* dst, size_t pitch, int w, int h) {
    int x = 2 * (blockIdx.x * blockDim.x + threadIdx.x), y = 2 * (blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= w || y >= h) return;
    float su = 0.f, sv = 0.f;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx) {
            uchar4 p = *reinterpret_cast<const uchar4*>(src + (y + dy) * srcPitch + (x + dx) * 4);
            float Y, U, V;
            rgbToYuv(p.x, p.y, p.z, Y, U, V);
            dst[(y + dy) * pitch + x + dx] = sat(Y);
            su += U; sv += V;
        }
    uint8_t* uv = dst + (size_t)h * pitch + (y / 2) * pitch + x;
    uv[0] = sat(su * 0.25f); uv[1] = sat(sv * 0.25f);
}

inline dim3 grid2(int w, int h, dim3 blk) { return dim3((w + blk.x - 1) / blk.x, (h + blk.y - 1) / blk.y); }
