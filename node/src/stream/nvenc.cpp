#include "nvenc.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <deque>

// A machine without the libraries is a normal one, so the loader says nothing.
#define FFNV_LOG_FUNC(...) ((void)0)
#define FFNV_DEBUG_LOG_FUNC(...) ((void)0)
#include <ffnvcodec/dynlink_loader.h>

namespace dv::stream {

namespace {

// Pictures kept to build on, so one from before a loss is still there.
constexpr uint32_t kReferences = 4;
// CUDA's name for memory that belongs to one buffer, which its headers spell out only in the SDK.
constexpr unsigned kDedicated = 1;

// CUDA and NVENC as this process loaded them, and a context on the GPU that draws.
struct Nvidia {
    CudaFunctions* cuda = nullptr;
    NvencFunctions* library = nullptr;
    NV_ENCODE_API_FUNCTION_LIST nvenc{};
    CUcontext context = nullptr;

    Nvidia() = default;
    Nvidia(const Nvidia&) = delete;
    Nvidia& operator=(const Nvidia&) = delete;
    ~Nvidia() {
        if (context) cuda->cuCtxDestroy(context);
        nvenc_free_functions(&library);
        cuda_free_functions(&cuda);
    }
};

// Makes the context this thread's for as long as it lives.
struct Current {
    explicit Current(const Nvidia& n) : nvidia(n) { nvidia.cuda->cuCtxPushCurrent(nvidia.context); }
    ~Current() {
        CUcontext was;
        nvidia.cuda->cuCtxPopCurrent(&was);
    }
    Current(const Current&) = delete;
    Current& operator=(const Current&) = delete;
    const Nvidia& nvidia;
};

struct Input final : EncoderInput {
    std::shared_ptr<Nvidia> nvidia;
    CUexternalMemory memory = nullptr;
    CUdeviceptr pixels = 0;

    ~Input() override {
        Current current(*nvidia);
        if (pixels) nvidia->cuda->cuMemFree(pixels);
        if (memory) nvidia->cuda->cuDestroyExternalMemory(memory);
    }
};

class Session final : public VideoEncoder {
public:
    explicit Session(std::shared_ptr<Nvidia> nvidia) : nvidia_(std::move(nvidia)), api_(nvidia_->nvenc) {}
    ~Session() override;

    bool open(const VideoFormat& format, std::span<const std::unique_ptr<EncoderInput>> inputs, std::string* why);
    std::optional<EncodedPicture> encode(uint32_t input, uint32_t number, bool from_nothing) override;
    void lost(uint32_t number) override;

private:
    bool ok(NVENCSTATUS status, const char* what, std::string* why);
    int can(NV_ENC_CAPS what);
    bool configure(const VideoFormat& format, std::string* why);
    bool add_input(const Input& input, std::string* why);
    std::optional<EncodedPicture> encode_mapped(const NV_ENC_MAP_INPUT_RESOURCE& input, uint32_t number, bool from_nothing);

    std::shared_ptr<Nvidia> nvidia_;
    NV_ENCODE_API_FUNCTION_LIST& api_;
    void* encoder_ = nullptr;
    NV_ENC_OUTPUT_PTR output_ = nullptr;
    std::vector<NV_ENC_REGISTERED_PTR> inputs_;
    VideoFormat format_;
    bool drops_references_ = false;
    // The pictures the next one can build on, oldest first, and the newest one encoded.
    std::deque<uint32_t> good_;
    uint32_t newest_ = 0;
};

Session::~Session() {
    if (!encoder_) return;
    Current current(*nvidia_);
    for (NV_ENC_REGISTERED_PTR r : inputs_) api_.nvEncUnregisterResource(encoder_, r);
    if (output_) api_.nvEncDestroyBitstreamBuffer(encoder_, output_);
    api_.nvEncDestroyEncoder(encoder_);
}

bool Session::ok(NVENCSTATUS status, const char* what, std::string* why) {
    if (status == NV_ENC_SUCCESS) return true;
    const char* more = encoder_ ? api_.nvEncGetLastErrorString(encoder_) : nullptr;
    if (why) *why = std::string("NVENC refused ") + what + " (" + std::to_string(int(status)) + ")" + (more && *more ? std::string(": ") + more : std::string());
    return false;
}

int Session::can(NV_ENC_CAPS what) {
    NV_ENC_CAPS_PARAM ask{};
    ask.version = NV_ENC_CAPS_PARAM_VER;
    ask.capsToQuery = what;
    int value = 0;
    api_.nvEncGetEncodeCaps(encoder_, NV_ENC_CODEC_HEVC_GUID, &ask, &value);
    return value;
}

// NVIDIA's settings for the least delay: the fastest preset, no picture held back, and only one that needs no other gets more bits than its share.
bool Session::configure(const VideoFormat& format, std::string* why) {
    const GUID codec = NV_ENC_CODEC_HEVC_GUID, preset = NV_ENC_PRESET_P1_GUID;
    constexpr NV_ENC_TUNING_INFO kTuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    NV_ENC_PRESET_CONFIG usual{};
    usual.version = NV_ENC_PRESET_CONFIG_VER;
    usual.presetCfg.version = NV_ENC_CONFIG_VER;
    if (!ok(api_.nvEncGetEncodePresetConfigEx(encoder_, codec, preset, kTuning, &usual), "its low-latency preset", why)) return false;
    const uint32_t rate = std::max(1u, uint32_t(format.rate + 0.5f));
    NV_ENC_CONFIG config = usual.presetCfg;
    config.gopLength = NVENC_INFINITE_GOPLENGTH;
    config.frameIntervalP = 1;
    NV_ENC_RC_PARAMS& bits = config.rcParams;
    bits.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    bits.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    bits.zeroReorderDelay = 1;
    bits.averageBitRate = bits.maxBitRate = format.bits_per_second;
    bits.vbvBufferSize = bits.vbvInitialDelay = format.bits_per_second / rate;
    // Held to the others' share, the picture that shows everything at once would be a blur until its squares come exactly.
    bits.lowDelayKeyFrameScale = 2;
    NV_ENC_CONFIG_HEVC& hevc = config.encodeCodecConfig.hevcConfig;
    hevc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
    hevc.repeatSPSPPS = 1;
    hevc.maxNumRefFramesInDPB = kReferences;
    hevc.enableAlphaLayerEncoding = format.alpha;
    // NVENC turns RGB into limited-range BT.601 itself; the picture keeps its own primaries and curve.
    NV_ENC_CONFIG_HEVC_VUI_PARAMETERS& colour = hevc.hevcVUIParameters;
    colour.videoSignalTypePresentFlag = 1;
    colour.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    colour.colourDescriptionPresentFlag = 1;
    colour.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_SMPTE432;
    colour.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_SRGB;
    colour.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_SMPTE170M;
    NV_ENC_INITIALIZE_PARAMS start{};
    start.version = NV_ENC_INITIALIZE_PARAMS_VER;
    start.encodeGUID = codec;
    start.presetGUID = preset;
    start.tuningInfo = kTuning;
    start.encodeWidth = start.darWidth = format.width;
    start.encodeHeight = start.darHeight = format.height;
    start.frameRateNum = rate;
    start.frameRateDen = 1;
    start.enablePTD = 1;
    start.encodeConfig = &config;
    return ok(api_.nvEncInitializeEncoder(encoder_, &start), "this video", why);
}

bool Session::add_input(const Input& input, std::string* why) {
    NV_ENC_REGISTER_RESOURCE r{};
    r.version = NV_ENC_REGISTER_RESOURCE_VER;
    r.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    r.width = format_.width;
    r.height = format_.height;
    r.pitch = format_.stride;
    r.resourceToRegister = reinterpret_cast<void*>(input.pixels);
    r.bufferFormat = NV_ENC_BUFFER_FORMAT_ABGR;
    r.bufferUsage = NV_ENC_INPUT_IMAGE;
    if (!ok(api_.nvEncRegisterResource(encoder_, &r), "its input memory", why)) return false;
    inputs_.push_back(r.registeredResource);
    return true;
}

bool Session::open(const VideoFormat& format, std::span<const std::unique_ptr<EncoderInput>> inputs, std::string* why) {
    Current current(*nvidia_);
    format_ = format;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session{};
    session.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    session.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    session.device = nvidia_->context;
    session.apiVersion = NVENCAPI_VERSION;
    if (!ok(api_.nvEncOpenEncodeSessionEx(&session, &encoder_), "another session", why)) return false;
    if (format.alpha && !can(NV_ENC_CAPS_SUPPORT_ALPHA_LAYER_ENCODING)) {
        *why = "this GPU encodes no transparency";
        return false;
    }
    drops_references_ = can(NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION);
    if (!configure(format, why)) return false;
    NV_ENC_CREATE_BITSTREAM_BUFFER output{};
    output.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    if (!ok(api_.nvEncCreateBitstreamBuffer(encoder_, &output), "an output buffer", why)) return false;
    output_ = output.bitstreamBuffer;
    return std::all_of(inputs.begin(), inputs.end(), [&](const auto& i) { return add_input(static_cast<const Input&>(*i), why); });
}

std::optional<EncodedPicture> Session::encode(uint32_t input, uint32_t number, bool from_nothing) {
    Current current(*nvidia_);
    NV_ENC_MAP_INPUT_RESOURCE mapped{};
    mapped.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapped.registeredResource = inputs_[input];
    if (api_.nvEncMapInputResource(encoder_, &mapped) != NV_ENC_SUCCESS) return std::nullopt;
    std::optional<EncodedPicture> out = encode_mapped(mapped, number, from_nothing || good_.empty());
    api_.nvEncUnmapInputResource(encoder_, mapped.mappedResource);
    return out;
}

std::optional<EncodedPicture> Session::encode_mapped(const NV_ENC_MAP_INPUT_RESOURCE& input, uint32_t number, bool from_nothing) {
    NV_ENC_PIC_PARAMS picture{};
    picture.version = NV_ENC_PIC_PARAMS_VER;
    picture.inputWidth = format_.width;
    picture.inputHeight = format_.height;
    picture.inputPitch = format_.stride;
    picture.inputBuffer = input.mappedResource;
    picture.bufferFmt = input.mappedBufferFmt;
    picture.outputBitstream = output_;
    picture.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    picture.inputTimeStamp = number;
    if (from_nothing) picture.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    if (api_.nvEncEncodePicture(encoder_, &picture) != NV_ENC_SUCCESS) return std::nullopt;
    NV_ENC_LOCK_BITSTREAM bits{};
    bits.version = NV_ENC_LOCK_BITSTREAM_VER;
    bits.outputBitstream = output_;
    if (api_.nvEncLockBitstream(encoder_, &bits) != NV_ENC_SUCCESS) return std::nullopt;
    const auto* bytes = static_cast<const std::byte*>(bits.bitstreamBufferPtr);
    EncodedPicture out;
    out.hevc.assign(bytes, bytes + bits.bitstreamSizeInBytes);
    if (bits.pictureType == NV_ENC_PIC_TYPE_IDR) good_.clear();
    api_.nvEncUnlockBitstream(encoder_, output_);
    out.after = good_.empty() ? 0 : good_.back();
    good_.push_back(number);
    newest_ = number;
    while (good_.front() + kReferences <= newest_) good_.pop_front();
    return out;
}

void Session::lost(uint32_t number) {
    Current current(*nvidia_);
    if (!drops_references_) good_.clear();
    for (uint32_t n = number; n <= newest_ && !good_.empty(); ++n) {
        if (std::find(good_.begin(), good_.end(), n) == good_.end()) continue;
        std::erase(good_, n);
        if (api_.nvEncInvalidateRefFrames(encoder_, n) != NV_ENC_SUCCESS) good_.clear();
    }
}

class Nvenc final : public Encoders {
public:
    explicit Nvenc(std::shared_ptr<Nvidia> nvidia) : nvidia_(std::move(nvidia)) {}

    std::unique_ptr<EncoderInput> make_input(render::VulkanDevice& device, uint64_t bytes) override {
        const std::optional<render::Shared> shared = device.create_shared(bytes);
        if (!shared) return nullptr;
        auto input = std::make_unique<Input>();
        input->nvidia = nvidia_;
        input->buffer = shared->buffer;
        Current current(*nvidia_);
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC opened{};
        opened.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
        opened.handle.fd = shared->fd;
        opened.size = shared->allocated;
        opened.flags = kDedicated;
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC whole{};
        whole.size = bytes;
        // CUDA closes the descriptor once it has taken it.
        const bool taken = nvidia_->cuda->cuImportExternalMemory(&input->memory, &opened) == CUDA_SUCCESS;
        if (!taken) close(shared->fd);
        if (taken && nvidia_->cuda->cuExternalMemoryGetMappedBuffer(&input->pixels, input->memory, &whole) == CUDA_SUCCESS) return input;
        device.destroy(shared->buffer);
        return nullptr;
    }

    std::unique_ptr<VideoEncoder> open(const VideoFormat& format, std::span<const std::unique_ptr<EncoderInput>> inputs, std::string* why) override {
        auto session = std::make_unique<Session>(nvidia_);
        if (!session->open(format, inputs, why)) return nullptr;
        return session;
    }

private:
    std::shared_ptr<Nvidia> nvidia_;
};

// CUDA's device with this id, by which Vulkan knows the same GPU.
std::optional<CUdevice> device_with(const CudaFunctions& cuda, const std::array<uint8_t, 16>& gpu) {
    int count = 0;
    if (!cuda.cuDeviceGetUuid || cuda.cuDeviceGetCount(&count) != CUDA_SUCCESS) return std::nullopt;
    for (int i = 0; i < count; ++i) {
        CUdevice device = 0;
        CUuuid id{};
        if (cuda.cuDeviceGet(&device, i) != CUDA_SUCCESS || cuda.cuDeviceGetUuid(&id, device) != CUDA_SUCCESS) continue;
        if (std::memcmp(id.bytes, gpu.data(), gpu.size()) == 0) return device;
    }
    return std::nullopt;
}

} // namespace

std::unique_ptr<Encoders> open_nvenc(const std::array<uint8_t, 16>& gpu, std::string* why) {
    auto nvidia = std::make_shared<Nvidia>();
    const auto none = [&](const char* reason) {
        *why = reason;
        return nullptr;
    };
    if (cuda_load_functions(&nvidia->cuda, nullptr) != 0 || nvidia->cuda->cuInit(0) != CUDA_SUCCESS) return none("this machine has no CUDA");
    if (!nvidia->cuda->cuImportExternalMemory) return none("this CUDA opens no Vulkan memory");
    if (nvenc_load_functions(&nvidia->library, nullptr) != 0) return none("this machine has no NVENC");
    const std::optional<CUdevice> device = device_with(*nvidia->cuda, gpu);
    if (!device) return none("the GPU that draws is not one CUDA knows");
    nvidia->nvenc.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (nvidia->library->NvEncodeAPICreateInstance(&nvidia->nvenc) != NV_ENC_SUCCESS) return none("this driver's NVENC is older than 12.1");
    CUcontext was;
    if (nvidia->cuda->cuCtxCreate(&nvidia->context, 0, *device) != CUDA_SUCCESS) return none("CUDA made no context");
    nvidia->cuda->cuCtxPopCurrent(&was);
    return std::make_unique<Nvenc>(std::move(nvidia));
}

} // namespace dv::stream
