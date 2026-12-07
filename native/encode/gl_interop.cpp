#include "gl_interop.h"

#include <GLES2/gl2.h>
#include <cudaGL.h>

#include <stdexcept>
#include <string>

namespace davinci::encode {

namespace {
void check(CUresult r, const char* what) {
    if (r == CUDA_SUCCESS) return;
    const char* name = nullptr;
    cuGetErrorName(r, &name);
    throw std::runtime_error(std::string(what) + " failed: " + (name ? name : "?"));
}
} // namespace

GlCudaTexture::GlCudaTexture(unsigned int glTexture, unsigned int glTarget) {
    CUgraphicsResource res;
    check(cuGraphicsGLRegisterImage(&res, glTexture, glTarget, CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY),
          "cuGraphicsGLRegisterImage");
    resource_ = res;
    check(cuGraphicsMapResources(1, &res, 0), "cuGraphicsMapResources");
    CUarray array;
    check(cuGraphicsSubResourceGetMappedArray(&array, res, 0, 0), "cuGraphicsSubResourceGetMappedArray");
    array_ = array;
}

GlCudaTexture::~GlCudaTexture() {
    auto res = static_cast<CUgraphicsResource>(resource_);
    if (res) {
        cuGraphicsUnmapResources(1, &res, 0);
        cuGraphicsUnregisterResource(res);
    }
}

} // namespace davinci::encode
