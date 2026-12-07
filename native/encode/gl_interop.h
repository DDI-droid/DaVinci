#pragma once
// Bridges a persistent GL texture into a CUDA array for NVENC input.

namespace davinci::encode {

class GlCudaTexture {
public:
    // Both a GL context owning glTexture and a CUDA context must be current.
    GlCudaTexture(unsigned int glTexture, unsigned int glTarget);
    ~GlCudaTexture();

    GlCudaTexture(const GlCudaTexture&) = delete;
    GlCudaTexture& operator=(const GlCudaTexture&) = delete;

    void* cudaArray() const { return array_; } // CUarray, valid for this object's lifetime

private:
    void* resource_ = nullptr; // CUgraphicsResource
    void* array_ = nullptr;    // CUarray
};

} // namespace davinci::encode
