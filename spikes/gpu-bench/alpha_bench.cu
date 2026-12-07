// HEVC alpha-layer encode: transparent-background clip, with vs without alpha, NV12+alphaBuffer or ABGR input.
#include "nvenc_util.h"
#include "scene.cuh"

#include <fstream>
#include <thread>

// Moving soft-edged disc (opaque) and a translucent box over a fully transparent background.
__device__ __forceinline__ void alphaScene(int x, int y, int t, int w, int h, float& r, float& g, float& b, float& a) {
    scenePixel(x, y, t, w, h, r, g, b);
    float cx = w * 0.5f + w * 0.3f * __sinf(t * 0.021f), cy = h * 0.5f + h * 0.3f * __cosf(t * 0.017f);
    float d = sqrtf((x - cx) * (x - cx) + (y - cy) * (y - cy));
    a = 255.f * fminf(fmaxf((h * 0.18f - d) / 6.f, 0.f), 1.f);
    int bx = (t * 5) % (w - 400), by = h / 8;
    if (x >= bx && x < bx + 400 && y >= by && y < by + 200) a = fmaxf(a, 110.f);
    if (a == 0.f) r = g = b = 0.f;
}

__global__ void genRGBAalpha(uint8_t* dst, size_t pitch, int w, int h, int t) {
    int x = blockIdx.x * blockDim.x + threadIdx.x, y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    float r, g, b, a;
    alphaScene(x, y, t, w, h, r, g, b, a);
    *reinterpret_cast<uchar4*>(dst + y * pitch + x * 4) = make_uchar4(sat(r), sat(g), sat(b), sat(a));
}

// Colour as NV12, alpha as a second NV12 surface (luma = alpha, chroma = 0x80).
__global__ void genNV12alpha(uint8_t* dst, uint8_t* alpha, size_t pitch, int w, int h, int t) {
    int x = 2 * (blockIdx.x * blockDim.x + threadIdx.x), y = 2 * (blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= w || y >= h) return;
    float su = 0.f, sv = 0.f;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx) {
            float r, g, b, a, Y, U, V;
            alphaScene(x + dx, y + dy, t, w, h, r, g, b, a);
            rgbToYuv(r, g, b, Y, U, V);
            dst[(y + dy) * pitch + x + dx] = sat(Y);
            alpha[(y + dy) * pitch + x + dx] = sat(a);
            su += U; sv += V;
        }
    size_t uvo = (size_t)h * pitch + (y / 2) * pitch + x;
    dst[uvo] = sat(su * 0.25f); dst[uvo + 1] = sat(sv * 0.25f);
    alpha[uvo] = 0x80; alpha[uvo + 1] = 0x80;
}

int main(int argc, char** argv) {
    EncCfg c;
    c.w = argInt(argc, argv, "w", 1920);
    c.h = argInt(argc, argv, "h", 1080);
    c.fps = argInt(argc, argv, "fps", 60);
    c.hevc = true;
    c.ll = argStr(argc, argv, "cfg", "ll") == "ll";
    c.nv12 = argStr(argc, argv, "fmt", "nv12") == "nv12";
    c.alpha = argInt(argc, argv, "alpha", 1);
    c.alphaRatio = argInt(argc, argv, "ratio", 0);
    c.bitrate = argInt(argc, argv, "br", defaultBitrate(c.w, c.fps));
    int frames = argInt(argc, argv, "frames", 1200), warm = argInt(argc, argv, "warm", 60), keep = argInt(argc, argv, "keep", 600);
    std::string dump = argStr(argc, argv, "dump", "");

    RTCK(cudaSetDevice(0));
    RTCK(cudaFree(0));
    CUcontext ctx;
    CUCK(cuCtxGetCurrent(&ctx));
    cudaDeviceProp prop;
    RTCK(cudaGetDeviceProperties(&prop, 0));
    Nvenc e;
    e.open(ctx);
    int cap = e.cap(NV_ENC_CODEC_HEVC_GUID, NV_ENC_CAPS_SUPPORT_ALPHA_LAYER_ENCODING);
    std::printf("CAP gpu=\"%s\" NV_ENC_CAPS_SUPPORT_ALPHA_LAYER_ENCODING(hevc)=%d\n", prop.name, cap);
    if (c.alpha && !cap) return 0;
    e.init(c);

    uint8_t *buf, *abuf = nullptr;
    size_t pitch;
    RTCK(cudaMallocPitch((void**)&buf, &pitch, c.nv12 ? c.w : c.w * 4, c.nv12 ? c.h * 3 / 2 : c.h));
    auto reg = e.reg(buf, NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR, (uint32_t)pitch);
    NV_ENC_REGISTERED_PTR areg = nullptr;
    if (c.nv12) {
        RTCK(cudaMalloc((void**)&abuf, pitch * c.h * 3 / 2));
        if (c.alpha) areg = e.reg(abuf, NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR, (uint32_t)pitch);
    }
    cudaStream_t st;
    RTCK(cudaStreamCreate(&st));

    std::vector<double> lat, bytes, abytes;
    std::vector<uint8_t> stream;
    dim3 blk(32, 8);
    auto period = std::chrono::nanoseconds(1000000000LL / c.fps);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < warm + frames; ++i) {
        std::this_thread::sleep_until(start + i * period);
        if (c.nv12) genNV12alpha<<<grid2(c.w / 2, c.h / 2, blk), blk, 0, st>>>(buf, abuf, pitch, c.w, c.h, i);
        else genRGBAalpha<<<grid2(c.w, c.h, blk), blk, 0, st>>>(buf, pitch, c.w, c.h, i);
        RTCK(cudaStreamSynchronize(st));
        double t0 = nowMs();
        NV_ENC_MAP_INPUT_RESOURCE mp{NV_ENC_MAP_INPUT_RESOURCE_VER}, ma{NV_ENC_MAP_INPUT_RESOURCE_VER};
        mp.registeredResource = reg;
        NVCK(e.fl.nvEncMapInputResource(e.enc, &mp));
        if (areg) { ma.registeredResource = areg; NVCK(e.fl.nvEncMapInputResource(e.enc, &ma)); }
        NV_ENC_PIC_PARAMS pp{};
        pp.version = NV_ENC_PIC_PARAMS_VER;
        pp.inputWidth = c.w; pp.inputHeight = c.h; pp.inputPitch = (uint32_t)pitch;
        pp.inputBuffer = mp.mappedResource;
        pp.alphaBuffer = areg ? ma.mappedResource : nullptr;
        pp.outputBitstream = e.bs;
        pp.bufferFmt = mp.mappedBufferFmt;
        pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pp.inputTimeStamp = i;
        NVCK(e.fl.nvEncEncodePicture(e.enc, &pp));
        NV_ENC_LOCK_BITSTREAM lp{};
        lp.version = NV_ENC_LOCK_BITSTREAM_VER;
        lp.outputBitstream = e.bs;
        NVCK(e.fl.nvEncLockBitstream(e.enc, &lp));
        double t1 = nowMs();
        if (!dump.empty() && i < keep) stream.insert(stream.end(), (uint8_t*)lp.bitstreamBufferPtr, (uint8_t*)lp.bitstreamBufferPtr + lp.bitstreamSizeInBytes);
        if (i >= warm) { lat.push_back(t1 - t0); bytes.push_back(lp.bitstreamSizeInBytes); abytes.push_back(lp.alphaLayerSizeInBytes); }
        NVCK(e.fl.nvEncUnlockBitstream(e.enc, e.bs));
        NVCK(e.fl.nvEncUnmapInputResource(e.enc, mp.mappedResource));
        if (areg) NVCK(e.fl.nvEncUnmapInputResource(e.enc, ma.mappedResource));
    }
    if (!dump.empty()) std::ofstream(dump, std::ios::binary).write((const char*)stream.data(), stream.size());
    Stats L = stats(lat), B = stats(bytes), A = stats(abytes);
    std::printf("RESULT alpha gpu=\"%s\" %dx%d@%d hevc fmt=%s cfg=%s alpha=%d ratio=%d frames=%d | lat_ms p50=%.3f p99=%.3f max=%.3f mean=%.3f | bytes mean=%.0f max=%.0f | alpha_bytes mean=%.0f | %s\n",
                prop.name, c.w, c.h, c.fps, c.nv12 ? "nv12+alphaBuffer" : "abgr", c.ll ? "ll" : "cur", (int)c.alpha, c.alphaRatio, frames,
                L.p50, L.p99, L.max, L.mean, B.mean, B.max, A.mean, e.describe().c_str());
    return 0;
}
