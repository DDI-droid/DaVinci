#pragma once
// Opens a real NVENC session bound to a real CUDA context.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace davinci::encode {

class NvencError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class NvencSession {
public:
    explicit NvencSession(int cudaDeviceOrdinal = 0);
    ~NvencSession();

    NvencSession(const NvencSession&) = delete;
    NvencSession& operator=(const NvencSession&) = delete;

    bool supportsH264() const { return supportsH264_; }

    // CUDA driver API version, not the NVIDIA display driver version.
    const std::string& cudaDriverApiVersion() const { return cudaDriverApiVersion_; }

    // Makes this session's CUDA context current on the calling thread.
    void makeCudaContextCurrent();

    void initialize(int width, int height, int fpsNum, int fpsDen);

    // cuArray must stay valid (mapped) for this session's lifetime.
    void registerInput(void* cuArray, int width, int height);

    std::vector<uint8_t> encodeFrame(bool forceIdr);

private:
    void* libHandle_ = nullptr;
    void* cudaContext_ = nullptr;
    void* encoder_ = nullptr;
    void* functionList_ = nullptr; // NV_ENCODE_API_FUNCTION_LIST*, owned
    void* bitstreamBuffer_ = nullptr; // NV_ENC_OUTPUT_PTR
    void* registeredResource_ = nullptr; // NV_ENC_REGISTERED_PTR
    bool supportsH264_ = false;
    bool initialized_ = false;
    int width_ = 0;
    int height_ = 0;
    uint64_t frameIndex_ = 0;
    std::string cudaDriverApiVersion_;
};

} // namespace davinci::encode
