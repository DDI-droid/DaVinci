// #1: direct NVENC submit->bitstream-ready latency, CUDA device-memory input, synthetic moving content.
#include "nvenc_util.h"
#include "scene.cuh"

#include <fstream>
#include <thread>

int main(int argc, char** argv) {
    EncCfg c;
    c.w = argInt(argc, argv, "w", 1920);
    c.h = argInt(argc, argv, "h", 1080);
    c.fps = argInt(argc, argv, "fps", 60);
    c.hevc = argStr(argc, argv, "codec", "h264") == "hevc";
    c.nv12 = argStr(argc, argv, "fmt", "nv12") == "nv12";
    c.ll = argStr(argc, argv, "cfg", "ll") == "ll";
    c.bitrate = argInt(argc, argv, "br", defaultBitrate(c.w, c.fps));
    int frames = argInt(argc, argv, "frames", 10000), warm = argInt(argc, argv, "warm", 120);
    bool pace = argInt(argc, argv, "pace", 1);
    std::string dump = argStr(argc, argv, "dump", ""), out = argStr(argc, argv, "out", "");
    int tbase = argInt(argc, argv, "tbase", 0);

    RTCK(cudaSetDevice(0));
    RTCK(cudaFree(0));
    CUcontext ctx;
    CUCK(cuCtxGetCurrent(&ctx));
    cudaDeviceProp prop;
    RTCK(cudaGetDeviceProperties(&prop, 0));

    Nvenc e;
    e.open(ctx);
    e.init(c);

    uint8_t* buf;
    size_t pitch;
    RTCK(cudaMallocPitch((void**)&buf, &pitch, c.nv12 ? c.w : c.w * 4, c.nv12 ? c.h * 3 / 2 : c.h));
    auto r = e.reg(buf, NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR, (uint32_t)pitch);
    cudaStream_t st;
    RTCK(cudaStreamCreate(&st));

    std::vector<double> lat, total;
    std::vector<uint32_t> bytes;
    std::vector<uint8_t> stream;
    lat.reserve(frames); total.reserve(frames); bytes.reserve(frames);
    dim3 blk(32, 8);
    auto period = std::chrono::nanoseconds(1000000000LL / c.fps);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < warm + frames; ++i) {
        if (pace) std::this_thread::sleep_until(start + i * period);
        if (c.nv12) genNV12<<<grid2(c.w / 2, c.h / 2, blk), blk, 0, st>>>(buf, pitch, c.w, c.h, tbase + i);
        else genRGBA<<<grid2(c.w, c.h, blk), blk, 0, st>>>(buf, pitch, c.w, c.h, tbase + i);
        RTCK(cudaStreamSynchronize(st));
        double t0 = nowMs(), ready;
        bool keep = !dump.empty() && i < 600;
        uint32_t n = e.encode(r, (uint32_t)pitch, &ready, keep ? &stream : nullptr);
        double t1 = nowMs();
        if (i >= warm) { lat.push_back(ready - t0); total.push_back(t1 - t0); bytes.push_back(n); }
    }
    double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (!dump.empty()) std::ofstream(dump, std::ios::binary).write((const char*)stream.data(), stream.size());

    Stats L = stats(lat), T = stats(total);
    std::vector<double> bd(bytes.begin(), bytes.end());
    Stats B = stats(bd);
    writeCols(out, {&lat, &bd});
    std::printf("RESULT gpu=\"%s\" %dx%d@%d codec=%s fmt=%s cfg=%s frames=%d pace=%d | lat_ms p50=%.3f p99=%.3f p999=%.3f max=%.3f mean=%.3f | incl_unmap p50=%.3f p99=%.3f | bytes mean=%.0f p50=%.0f max=%.0f | wall_s=%.1f | %s\n",
                prop.name, c.w, c.h, c.fps, c.hevc ? "hevc" : "h264", c.nv12 ? "nv12" : "rgba", c.ll ? "ll" : "cur", frames, (int)pace,
                L.p50, L.p99, L.p999, L.max, L.mean, T.p50, T.p99, B.mean, B.p50, B.max, wall, e.describe().c_str());
    e.unreg(r);
    e.close();
    cudaFree(buf);
    return 0;
}
