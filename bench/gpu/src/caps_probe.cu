// Encoder capabilities the stream design relies on, per codec, and how many encode sessions the GPU allows at once.
#include "nvenc_util.h"

#include <cuda_runtime.h>

struct CapName {
    NV_ENC_CAPS cap;
    const char* name;
};

static const CapName kCaps[] = {
    {NV_ENC_CAPS_SUPPORT_TEMPORAL_SVC, "temporal_svc"},
    {NV_ENC_CAPS_NUM_MAX_TEMPORAL_LAYERS, "max_temporal_layers"},
    {NV_ENC_CAPS_SUPPORT_HIERARCHICAL_PFRAMES, "hierarchical_p"},
    {NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION, "ref_pic_invalidation"},
    {NV_ENC_CAPS_NUM_MAX_LTR_FRAMES, "max_ltr_frames"},
    {NV_ENC_CAPS_SUPPORT_INTRA_REFRESH, "intra_refresh"},
    {NV_ENC_CAPS_SUPPORT_LOSSLESS_ENCODE, "lossless"},
    {NV_ENC_CAPS_SUPPORT_YUV444_ENCODE, "yuv444"},
    {NV_ENC_CAPS_SUPPORT_ALPHA_LAYER_ENCODING, "alpha_layer"},
    {NV_ENC_CAPS_SUPPORT_DYN_RES_CHANGE, "dynamic_resolution"},
    {NV_ENC_CAPS_SUPPORT_10BIT_ENCODE, "10bit"},
    {NV_ENC_CAPS_WIDTH_MAX, "width_max"},
    {NV_ENC_CAPS_HEIGHT_MAX, "height_max"},
    {NV_ENC_CAPS_NUM_ENCODER_ENGINES, "encoder_engines"},
};

int main(int argc, char** argv) {
    int maxSessions = argInt(argc, argv, "max", 64);
    RTCK(cudaSetDevice(0));
    RTCK(cudaFree(0));
    CUcontext ctx;
    CUCK(cuCtxGetCurrent(&ctx));
    cudaDeviceProp prop;
    RTCK(cudaGetDeviceProperties(&prop, 0));

    Nvenc probe;
    probe.open(ctx);
    struct Codec {
        GUID g;
        const char* name;
    } codecs[] = {{NV_ENC_CODEC_H264_GUID, "h264"}, {NV_ENC_CODEC_HEVC_GUID, "hevc"}, {NV_ENC_CODEC_AV1_GUID, "av1"}};
    uint32_t n = 0;
    probe.fl.nvEncGetEncodeGUIDCount(probe.enc, &n);
    std::vector<GUID> have(n);
    probe.fl.nvEncGetEncodeGUIDs(probe.enc, have.data(), n, &n);
    for (const Codec& c : codecs) {
        bool ok = false;
        for (const GUID& g : have) ok |= std::memcmp(&g, &c.g, sizeof(GUID)) == 0;
        std::printf("CAP gpu=\"%s\" codec=%s supported=%d", prop.name, c.name, ok ? 1 : 0);
        if (ok)
            for (const CapName& k : kCaps) std::printf(" %s=%d", k.name, probe.cap(c.g, k.cap));
        std::printf("\n");
    }
    probe.close();

    std::vector<Nvenc> open;
    open.reserve(size_t(maxSessions));
    int reached = 0;
    NVENCSTATUS fail = NV_ENC_SUCCESS;
    for (int i = 0; i < maxSessions; ++i) {
        Nvenc e;
        void* lib = dlopen("libnvidia-encode.so.1", RTLD_NOW);
        auto create = reinterpret_cast<NVENCSTATUS (*)(NV_ENCODE_API_FUNCTION_LIST*)>(dlsym(lib, "NvEncodeAPICreateInstance"));
        e.fl.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        create(&e.fl);
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp{};
        sp.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        sp.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        sp.device = ctx;
        sp.apiVersion = NVENCAPI_VERSION;
        fail = e.fl.nvEncOpenEncodeSessionEx(&sp, &e.enc);
        if (fail != NV_ENC_SUCCESS) break;
        NV_ENC_PRESET_CONFIG pc{};
        pc.version = NV_ENC_PRESET_CONFIG_VER;
        pc.presetCfg.version = NV_ENC_CONFIG_VER;
        e.fl.nvEncGetEncodePresetConfigEx(e.enc, NV_ENC_CODEC_HEVC_GUID, NV_ENC_PRESET_P1_GUID, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc);
        NV_ENC_INITIALIZE_PARAMS ip{};
        ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
        ip.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
        ip.presetGUID = NV_ENC_PRESET_P1_GUID;
        ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
        ip.encodeWidth = ip.darWidth = 1920;
        ip.encodeHeight = ip.darHeight = 1080;
        ip.frameRateNum = 60;
        ip.frameRateDen = 1;
        ip.enablePTD = 1;
        ip.encodeConfig = &pc.presetCfg;
        fail = e.fl.nvEncInitializeEncoder(e.enc, &ip);
        if (fail != NV_ENC_SUCCESS) {
            e.fl.nvEncDestroyEncoder(e.enc);
            break;
        }
        open.push_back(e);
        reached = i + 1;
    }
    std::printf("CAP gpu=\"%s\" concurrent_hevc_1080p_sessions=%d%s stop_status=%d\n", prop.name, reached,
                reached == maxSessions ? "+" : "", int(fail));
    for (Nvenc& e : open) e.close();
    return 0;
}
