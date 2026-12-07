#include "nvenc_session.h"

#include <cuda.h>
#include <ffnvcodec/nvEncodeAPI.h>

#include <cstring>
#include <dlfcn.h>
#include <sstream>

namespace davinci::encode {

namespace {

void checkCuda(CUresult r, const char* what) {
    if (r == CUDA_SUCCESS) return;
    const char* name = nullptr;
    cuGetErrorName(r, &name);
    std::ostringstream s;
    s << what << " failed: CUresult " << r << " (" << (name ? name : "?") << ")";
    throw NvencError(s.str());
}

void checkNvenc(NVENCSTATUS s, const char* what) {
    if (s == NV_ENC_SUCCESS) return;
    std::ostringstream os;
    os << what << " failed: NVENCSTATUS " << s;
    throw NvencError(os.str());
}

bool guidEquals(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

} // namespace

NvencSession::NvencSession(int cudaDeviceOrdinal) {
    // dlopen, not linked at build time — see CMakeLists.txt for why.
    libHandle_ = dlopen("libnvidia-encode.so.1", RTLD_NOW);
    if (!libHandle_) {
        throw NvencError(std::string("dlopen(libnvidia-encode.so.1) failed: ") + dlerror());
    }
    auto createInstance = reinterpret_cast<NVENCSTATUS (NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*)>(
        dlsym(libHandle_, "NvEncodeAPICreateInstance"));
    if (!createInstance) {
        throw NvencError("dlsym(NvEncodeAPICreateInstance) failed");
    }

    checkCuda(cuInit(0), "cuInit");
    int driverVersion = 0;
    checkCuda(cuDriverGetVersion(&driverVersion), "cuDriverGetVersion");
    cudaDriverApiVersion_ = std::to_string(driverVersion / 1000) + "." +
                            std::to_string((driverVersion % 1000) / 10);

    CUdevice cuDevice;
    checkCuda(cuDeviceGet(&cuDevice, cudaDeviceOrdinal), "cuDeviceGet");
    CUcontext cuCtx;
    checkCuda(cuCtxCreate(&cuCtx, nullptr, 0, cuDevice), "cuCtxCreate"); // nullptr = regular context
    cudaContext_ = cuCtx;

    auto* functionList = new NV_ENCODE_API_FUNCTION_LIST{};
    functionList->version = NV_ENCODE_API_FUNCTION_LIST_VER;
    checkNvenc(createInstance(functionList), "NvEncodeAPICreateInstance");
    functionList_ = functionList;

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sessionParams = {};
    sessionParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sessionParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    sessionParams.device = cudaContext_;
    sessionParams.apiVersion = NVENCAPI_VERSION;
    checkNvenc(functionList->nvEncOpenEncodeSessionEx(&sessionParams, &encoder_),
               "nvEncOpenEncodeSessionEx");

    uint32_t guidCount = 0;
    checkNvenc(functionList->nvEncGetEncodeGUIDCount(encoder_, &guidCount),
               "nvEncGetEncodeGUIDCount");
    std::vector<GUID> guids(guidCount);
    uint32_t guidCountReturned = 0;
    checkNvenc(functionList->nvEncGetEncodeGUIDs(encoder_, guids.data(), guidCount, &guidCountReturned),
               "nvEncGetEncodeGUIDs");
    for (uint32_t i = 0; i < guidCountReturned; ++i) {
        if (guidEquals(guids[i], NV_ENC_CODEC_H264_GUID)) {
            supportsH264_ = true;
            break;
        }
    }
}

NvencSession::~NvencSession() {
    auto* functionList = static_cast<NV_ENCODE_API_FUNCTION_LIST*>(functionList_);
    if (functionList && encoder_) {
        if (registeredResource_) functionList->nvEncUnregisterResource(encoder_, registeredResource_);
        if (bitstreamBuffer_) functionList->nvEncDestroyBitstreamBuffer(encoder_, bitstreamBuffer_);
        functionList->nvEncDestroyEncoder(encoder_);
    }
    delete functionList;
    if (cudaContext_) cuCtxDestroy(static_cast<CUcontext>(cudaContext_));
    if (libHandle_) dlclose(libHandle_);
}

void NvencSession::makeCudaContextCurrent() {
    checkCuda(cuCtxSetCurrent(static_cast<CUcontext>(cudaContext_)), "cuCtxSetCurrent");
}

void NvencSession::initialize(int width, int height, int fpsNum, int fpsDen) {
    auto* functionList = static_cast<NV_ENCODE_API_FUNCTION_LIST*>(functionList_);

    NV_ENC_PRESET_CONFIG presetCfg = {};
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    checkNvenc(functionList->nvEncGetEncodePresetConfigEx(
                   encoder_, NV_ENC_CODEC_H264_GUID, NV_ENC_PRESET_P4_GUID,
                   NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &presetCfg),
               "nvEncGetEncodePresetConfigEx");

    NV_ENC_INITIALIZE_PARAMS initParams = {};
    initParams.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams.encodeGUID = NV_ENC_CODEC_H264_GUID;
    initParams.presetGUID = NV_ENC_PRESET_P4_GUID;
    initParams.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    initParams.encodeWidth = static_cast<uint32_t>(width);
    initParams.encodeHeight = static_cast<uint32_t>(height);
    initParams.darWidth = static_cast<uint32_t>(width);
    initParams.darHeight = static_cast<uint32_t>(height);
    initParams.frameRateNum = static_cast<uint32_t>(fpsNum);
    initParams.frameRateDen = static_cast<uint32_t>(fpsDen);
    initParams.enablePTD = 1;
    initParams.encodeConfig = &presetCfg.presetCfg;
    checkNvenc(functionList->nvEncInitializeEncoder(encoder_, &initParams), "nvEncInitializeEncoder");

    NV_ENC_CREATE_BITSTREAM_BUFFER bitstreamParams = {};
    bitstreamParams.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    checkNvenc(functionList->nvEncCreateBitstreamBuffer(encoder_, &bitstreamParams),
               "nvEncCreateBitstreamBuffer");
    bitstreamBuffer_ = bitstreamParams.bitstreamBuffer;

    width_ = width;
    height_ = height;
    initialized_ = true;
}

void NvencSession::registerInput(void* cuArray, int width, int height) {
    auto* functionList = static_cast<NV_ENCODE_API_FUNCTION_LIST*>(functionList_);
    NV_ENC_REGISTER_RESOURCE reg = {};
    reg.version = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY;
    reg.width = static_cast<uint32_t>(width);
    reg.height = static_cast<uint32_t>(height);
    reg.pitch = static_cast<uint32_t>(width) * 4; // RGBA8
    reg.resourceToRegister = cuArray;
    reg.bufferFormat = NV_ENC_BUFFER_FORMAT_ABGR;
    reg.bufferUsage = NV_ENC_INPUT_IMAGE;
    checkNvenc(functionList->nvEncRegisterResource(encoder_, &reg), "nvEncRegisterResource");
    registeredResource_ = reg.registeredResource;
}

std::vector<uint8_t> NvencSession::encodeFrame(bool forceIdr) {
    auto* functionList = static_cast<NV_ENCODE_API_FUNCTION_LIST*>(functionList_);

    NV_ENC_MAP_INPUT_RESOURCE mapParams = {};
    mapParams.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapParams.registeredResource = registeredResource_;
    checkNvenc(functionList->nvEncMapInputResource(encoder_, &mapParams), "nvEncMapInputResource");

    NV_ENC_PIC_PARAMS picParams = {};
    picParams.version = NV_ENC_PIC_PARAMS_VER;
    picParams.inputWidth = static_cast<uint32_t>(width_);
    picParams.inputHeight = static_cast<uint32_t>(height_);
    picParams.inputPitch = static_cast<uint32_t>(width_);
    picParams.inputBuffer = mapParams.mappedResource;
    picParams.outputBitstream = bitstreamBuffer_;
    picParams.bufferFmt = mapParams.mappedBufferFmt;
    picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    picParams.inputTimeStamp = frameIndex_++;
    if (forceIdr) picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;

    NVENCSTATUS encStatus = functionList->nvEncEncodePicture(encoder_, &picParams);
    if (encStatus != NV_ENC_SUCCESS) {
        functionList->nvEncUnmapInputResource(encoder_, mapParams.mappedResource);
        checkNvenc(encStatus, "nvEncEncodePicture");
    }

    NV_ENC_LOCK_BITSTREAM lockParams = {};
    lockParams.version = NV_ENC_LOCK_BITSTREAM_VER;
    lockParams.outputBitstream = bitstreamBuffer_;
    checkNvenc(functionList->nvEncLockBitstream(encoder_, &lockParams), "nvEncLockBitstream");

    std::vector<uint8_t> out(lockParams.bitstreamSizeInBytes);
    std::memcpy(out.data(), lockParams.bitstreamBufferPtr, lockParams.bitstreamSizeInBytes);

    checkNvenc(functionList->nvEncUnlockBitstream(encoder_, bitstreamBuffer_), "nvEncUnlockBitstream");
    checkNvenc(functionList->nvEncUnmapInputResource(encoder_, mapParams.mappedResource),
               "nvEncUnmapInputResource");

    return out;
}

} // namespace davinci::encode
