#pragma once
// Headless off-screen GL context: no window, no X11/Wayland, no compositor.

#include "gpu_device.h"

#include <cstdint>
#include <string>

namespace davinci::render {

// The GL API/version actually negotiated, never assumed.
struct GLApiVersion {
    bool isGLES = true;
    int major = 0;
    int minor = 0;
    std::string toString() const;
};

// Owns one EGL display + context. Not thread-safe.
class HeadlessContext {
public:
    explicit HeadlessContext(const GpuDevice& device);
    ~HeadlessContext();

    HeadlessContext(const HeadlessContext&) = delete;
    HeadlessContext& operator=(const HeadlessContext&) = delete;

    void makeCurrent();
    void finish(); // only needed before a CPU readback

    const GLApiVersion& apiVersion() const { return apiVersion_; }
    const char* glRenderer() const { return glRenderer_.c_str(); }
    const char* glVendor() const { return glVendor_.c_str(); }

private:
    void* eglDisplay_ = nullptr;
    void* eglContext_ = nullptr;
    GLApiVersion apiVersion_;
    std::string glRenderer_;
    std::string glVendor_;
};

} // namespace davinci::render
