// e2e_probe: renders a frame, hands its GPU texture to NVENC via CUDA-GL interop, encodes it.
// Closes the render-to-encode loop end to end.

#include "gl_interop.h"
#include "nvenc_session.h"

#include "../render/gpu_device.h"
#include "../render/headless_context.h"
#include "../render/render_target.h"

#include <GLES2/gl2.h>

#include <cstdio>
#include <string>

using namespace davinci;

int main() {
    try {
        auto devices = render::enumerateGpuDevices();
        std::string reason;
        render::GpuDevice device = devices.empty()
            ? render::GpuDevice{}
            : render::pickBestGpuDevice(devices, &reason);
        if (!reason.empty()) std::printf("%s\n", reason.c_str());

        constexpr int W = 256, H = 256;
        render::HeadlessContext ctx(device);
        ctx.makeCurrent();
        render::RenderTarget target(W, H);
        target.bind();
        glClearColor(0.2f, 0.4f, 0.6f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        ctx.finish();

        encode::NvencSession session(0);
        if (!session.supportsH264()) {
            std::printf("FAIL: NVENC session does not support H264\n");
            return 1;
        }
        session.initialize(W, H, 30, 1);

        session.makeCudaContextCurrent();
        encode::GlCudaTexture interopTex(target.colorTexture(), GL_TEXTURE_2D);
        session.registerInput(interopTex.cudaArray(), W, H);

        auto bitstream = session.encodeFrame(/*forceIdr=*/true);
        std::printf("encoded %zu bytes\n", bitstream.size());
        bool looksLikeH264 = bitstream.size() > 4 &&
            bitstream[0] == 0 && bitstream[1] == 0 &&
            (bitstream[2] == 1 || (bitstream[2] == 0 && bitstream[3] == 1));
        if (!looksLikeH264) {
            std::printf("FAIL: output does not start with an Annex B start code\n");
            return 1;
        }
        std::printf("PASS: render-to-encode produced a real H264 bitstream\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
