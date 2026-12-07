// nvenc_probe: opens a real NVENC session and confirms H264 support.

#include "nvenc_session.h"

#include <cstdio>

int main() {
    try {
        davinci::encode::NvencSession session(0);
        std::printf("cuda_driver_api=%s h264_supported=%s\n",
                    session.cudaDriverApiVersion().c_str(),
                    session.supportsH264() ? "yes" : "no");
        if (!session.supportsH264()) {
            std::printf("FAIL: NVENC session opened but does not report H264 support\n");
            return 1;
        }
        std::printf("PASS: NVENC session opened against a real CUDA context, H264 confirmed\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
