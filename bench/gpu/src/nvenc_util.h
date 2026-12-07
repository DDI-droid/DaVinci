#pragma once
// Minimal direct-NVENC session: dlopen, configure (current-code or NVIDIA low-latency), register, encode.
#include <cuda.h>
#include <dlfcn.h>
#include <ffnvcodec/nvEncodeAPI.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define NVCK(x) do { NVENCSTATUS s_ = (x); if (s_ != NV_ENC_SUCCESS) { std::fprintf(stderr, "%s:%d %s -> %d\n", __FILE__, __LINE__, #x, (int)s_); std::exit(2); } } while (0)
#define CUCK(x) do { CUresult r_ = (x); if (r_ != CUDA_SUCCESS) { const char* m_ = ""; cuGetErrorString(r_, &m_); std::fprintf(stderr, "%s:%d %s -> %s\n", __FILE__, __LINE__, #x, m_); std::exit(3); } } while (0)
#define RTCK(x) do { cudaError_t e_ = (x); if (e_ != cudaSuccess) { std::fprintf(stderr, "%s:%d %s -> %s\n", __FILE__, __LINE__, #x, cudaGetErrorString(e_)); std::exit(4); } } while (0)

struct EncCfg {
    int w = 1920, h = 1080, fps = 60;
    bool hevc = false, nv12 = true, ll = false, alpha = false;
    int bitrate = 0, alphaRatio = 0;
};

inline double nowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Stats {
    double p50, p99, p999, max, mean;
};
inline Stats stats(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    double s = 0; for (double x : v) s += x;
    auto q = [&](double p) { return v[std::min(v.size() - 1, (size_t)(p * (v.size() - 1) + 0.5))]; };
    return {q(0.5), q(0.99), q(0.999), v.back(), s / v.size()};
}

struct Nvenc {
    NV_ENCODE_API_FUNCTION_LIST fl{};
    void* enc = nullptr;
    NV_ENC_OUTPUT_PTR bs = nullptr;
    EncCfg c;
    NV_ENC_CONFIG eff{};
    uint64_t ts = 0;

    void open(CUcontext ctx) {
        void* lib = dlopen("libnvidia-encode.so.1", RTLD_NOW);
        if (!lib) { std::fprintf(stderr, "dlopen libnvidia-encode.so.1: %s\n", dlerror()); std::exit(2); }
        auto create = reinterpret_cast<NVENCSTATUS (*)(NV_ENCODE_API_FUNCTION_LIST*)>(dlsym(lib, "NvEncodeAPICreateInstance"));
        fl.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        NVCK(create(&fl));
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp{};
        sp.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        sp.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        sp.device = ctx;
        sp.apiVersion = NVENCAPI_VERSION;
        NVCK(fl.nvEncOpenEncodeSessionEx(&sp, &enc));
    }

    int cap(GUID codec, NV_ENC_CAPS which) {
        NV_ENC_CAPS_PARAM p{}; p.version = NV_ENC_CAPS_PARAM_VER; p.capsToQuery = which;
        int v = 0; fl.nvEncGetEncodeCaps(enc, codec, &p, &v); return v;
    }

    void init(const EncCfg& cfg) {
        c = cfg;
        GUID codec = c.hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
        GUID preset = c.ll ? NV_ENC_PRESET_P1_GUID : NV_ENC_PRESET_P4_GUID;
        NV_ENC_PRESET_CONFIG pc{};
        pc.version = NV_ENC_PRESET_CONFIG_VER;
        pc.presetCfg.version = NV_ENC_CONFIG_VER;
        NVCK(fl.nvEncGetEncodePresetConfigEx(enc, codec, preset, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc));
        NV_ENC_CONFIG cf = pc.presetCfg;
        if (c.ll) {
            uint32_t br = c.bitrate;
            cf.gopLength = NVENC_INFINITE_GOPLENGTH;
            cf.frameIntervalP = 1;
            cf.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
            cf.rcParams.multiPass = NV_ENC_MULTI_PASS_DISABLED;
            cf.rcParams.averageBitRate = br;
            cf.rcParams.maxBitRate = br;
            cf.rcParams.vbvBufferSize = br / c.fps;
            cf.rcParams.vbvInitialDelay = br / c.fps;
            bool ir = cap(codec, NV_ENC_CAPS_SUPPORT_INTRA_REFRESH);
            if (c.hevc) {
                auto& hc = cf.encodeCodecConfig.hevcConfig;
                hc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
                hc.repeatSPSPPS = 1;
                if (ir) { hc.enableIntraRefresh = 1; hc.intraRefreshPeriod = c.fps; hc.intraRefreshCnt = c.fps - 1; hc.outputRecoveryPointSEI = 1; }
            } else {
                auto& hc = cf.encodeCodecConfig.h264Config;
                hc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
                hc.repeatSPSPPS = 1;
                if (ir) { hc.enableIntraRefresh = 1; hc.intraRefreshPeriod = c.fps; hc.intraRefreshCnt = c.fps - 1; hc.outputRecoveryPointSEI = 1; }
            }
            if (!ir) std::fprintf(stderr, "intra refresh unsupported\n");
        }
        if (c.hevc && c.alpha) {
            cf.encodeCodecConfig.hevcConfig.enableAlphaLayerEncoding = 1;
            if (c.alphaRatio) cf.rcParams.alphaLayerBitrateRatio = c.alphaRatio;
        }
        NV_ENC_INITIALIZE_PARAMS ip{};
        ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
        ip.encodeGUID = codec;
        ip.presetGUID = preset;
        ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        ip.encodeWidth = ip.darWidth = c.w;
        ip.encodeHeight = ip.darHeight = c.h;
        ip.frameRateNum = c.fps;
        ip.frameRateDen = 1;
        ip.enablePTD = 1;
        ip.enableEncodeAsync = 0;
        ip.encodeConfig = &cf;
        NVCK(fl.nvEncInitializeEncoder(enc, &ip));

        eff = cf;

        NV_ENC_CREATE_BITSTREAM_BUFFER bp{};
        bp.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
        NVCK(fl.nvEncCreateBitstreamBuffer(enc, &bp));
        bs = bp.bitstreamBuffer;
    }

    std::string describe() {
        const auto& r = eff.rcParams;
        const char* rc = r.rateControlMode == NV_ENC_PARAMS_RC_CBR ? "CBR" : r.rateControlMode == NV_ENC_PARAMS_RC_VBR ? "VBR" : r.rateControlMode == NV_ENC_PARAMS_RC_CONSTQP ? "CQP" : "?";
        uint32_t idr = c.hevc ? eff.encodeCodecConfig.hevcConfig.idrPeriod : eff.encodeCodecConfig.h264Config.idrPeriod;
        uint32_t ir = c.hevc ? eff.encodeCodecConfig.hevcConfig.enableIntraRefresh : eff.encodeCodecConfig.h264Config.enableIntraRefresh;
        char b[256];
        std::snprintf(b, sizeof b, "rc=%s avgbr=%u maxbr=%u vbv=%u gop=%d idr=%d bframesP=%u multipass=%d aq=%u ir=%u",
                      rc, r.averageBitRate, r.maxBitRate, r.vbvBufferSize, (int)eff.gopLength, (int)idr,
                      eff.frameIntervalP, (int)r.multiPass, r.enableAQ, ir);
        return b;
    }

    NV_ENC_REGISTERED_PTR reg(void* res, NV_ENC_INPUT_RESOURCE_TYPE type, uint32_t pitch) {
        NV_ENC_REGISTER_RESOURCE r{};
        r.version = NV_ENC_REGISTER_RESOURCE_VER;
        r.resourceType = type;
        r.width = c.w; r.height = c.h; r.pitch = pitch;
        r.resourceToRegister = res;
        r.bufferFormat = c.nv12 ? NV_ENC_BUFFER_FORMAT_NV12 : NV_ENC_BUFFER_FORMAT_ABGR;
        r.bufferUsage = NV_ENC_INPUT_IMAGE;
        NVCK(fl.nvEncRegisterResource(enc, &r));
        return r.registeredResource;
    }

    void unreg(NV_ENC_REGISTERED_PTR r) { fl.nvEncUnregisterResource(enc, r); }

    // Map, encode, lock (bitstream ready), unlock, unmap; returns bytes, readyMs = time the bitstream was locked.
    uint32_t encode(NV_ENC_REGISTERED_PTR r, uint32_t pitch, double* readyMs, std::vector<uint8_t>* out = nullptr) {
        NV_ENC_MAP_INPUT_RESOURCE mp{};
        mp.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        mp.registeredResource = r;
        NVCK(fl.nvEncMapInputResource(enc, &mp));
        NV_ENC_PIC_PARAMS pp{};
        pp.version = NV_ENC_PIC_PARAMS_VER;
        pp.inputWidth = c.w; pp.inputHeight = c.h; pp.inputPitch = pitch;
        pp.inputBuffer = mp.mappedResource;
        pp.outputBitstream = bs;
        pp.bufferFmt = mp.mappedBufferFmt;
        pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pp.inputTimeStamp = ts++;
        NVCK(fl.nvEncEncodePicture(enc, &pp));
        NV_ENC_LOCK_BITSTREAM lp{};
        lp.version = NV_ENC_LOCK_BITSTREAM_VER;
        lp.outputBitstream = bs;
        NVCK(fl.nvEncLockBitstream(enc, &lp));
        *readyMs = nowMs();
        uint32_t n = lp.bitstreamSizeInBytes;
        if (out) out->insert(out->end(), (uint8_t*)lp.bitstreamBufferPtr, (uint8_t*)lp.bitstreamBufferPtr + n);
        NVCK(fl.nvEncUnlockBitstream(enc, bs));
        NVCK(fl.nvEncUnmapInputResource(enc, mp.mappedResource));
        return n;
    }

    void close() {
        if (bs) fl.nvEncDestroyBitstreamBuffer(enc, bs);
        if (enc) fl.nvEncDestroyEncoder(enc);
        bs = nullptr; enc = nullptr;
    }
};

// Per-frame rows (one column per vector) so chunked runs can be pooled later.
inline void writeCols(const std::string& path, const std::vector<const std::vector<double>*>& cols) {
    if (path.empty()) return;
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) return;
    for (size_t r = 0; r < cols[0]->size(); ++r) {
        for (size_t k = 0; k < cols.size(); ++k) std::fprintf(f, k ? " %.4f" : "%.4f", (*cols[k])[r]);
        std::fputc('\n', f);
    }
    std::fclose(f);
}

inline int defaultBitrate(int w, int fps) {
    if (w >= 3840) return 50000000;
    if (w >= 2560) return fps > 60 ? 40000000 : 30000000;
    return 20000000;
}

inline bool argFlag(int argc, char** argv, const char* key, std::string* val) {
    size_t n = std::strlen(key);
    for (int i = 1; i < argc; ++i)
        if (!std::strncmp(argv[i], key, n) && argv[i][n] == '=') { *val = argv[i] + n + 1; return true; }
    return false;
}
inline int argInt(int argc, char** argv, const char* key, int def) {
    std::string v; return argFlag(argc, argv, key, &v) ? std::atoi(v.c_str()) : def;
}
inline std::string argStr(int argc, char** argv, const char* key, const char* def) {
    std::string v; return argFlag(argc, argv, key, &v) ? v : def;
}
