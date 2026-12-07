// Our own RGBA -> NV12 conversion: GPU time per frame (CUDA events), linear RGBA source.
#include "nvenc_util.h"
#include "scene.cuh"

int main(int argc, char** argv) {
    int w = argInt(argc, argv, "w", 1920), h = argInt(argc, argv, "h", 1080), iters = argInt(argc, argv, "iters", 2000);
    RTCK(cudaSetDevice(0));
    cudaDeviceProp prop;
    RTCK(cudaGetDeviceProperties(&prop, 0));
    uint8_t *rgba, *nv12;
    size_t rp, np;
    RTCK(cudaMallocPitch((void**)&rgba, &rp, w * 4, h));
    RTCK(cudaMallocPitch((void**)&nv12, &np, w, h * 3 / 2));
    dim3 blk(32, 8);
    cudaEvent_t a, b;
    RTCK(cudaEventCreate(&a));
    RTCK(cudaEventCreate(&b));
    std::vector<double> g;
    for (int i = 0; i < iters + 50; ++i) {
        genRGBA<<<grid2(w, h, blk), blk>>>(rgba, rp, w, h, i);
        RTCK(cudaEventRecord(a));
        rgbaLinearToNV12<<<grid2(w / 2, h / 2, blk), blk>>>(rgba, rp, nv12, np, w, h);
        RTCK(cudaEventRecord(b));
        RTCK(cudaEventSynchronize(b));
        float ms = 0;
        RTCK(cudaEventElapsedTime(&ms, a, b));
        if (i >= 50) g.push_back(ms);
    }
    Stats S = stats(g);
    std::printf("RESULT conv gpu=\"%s\" %dx%d rgba->nv12 own-kernel iters=%d | gpu_ms p50=%.4f p99=%.4f max=%.4f\n",
                prop.name, w, h, iters, S.p50, S.p99, S.max);
    return 0;
}
