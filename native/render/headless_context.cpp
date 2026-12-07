#include "headless_context.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace davinci::render {

std::string GLApiVersion::toString() const {
    return (isGLES ? std::string("GLES ") : std::string("OpenGL ")) +
           std::to_string(major) + "." + std::to_string(minor);
}

namespace {

[[noreturn]] void fail(const char* what) {
    EGLint err = eglGetError();
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%04x", err);
    throw std::runtime_error(std::string(what) + " failed: EGL error 0x" + buf);
}

bool hasExtension(EGLDisplay dpy, const char* name) {
    const char* exts = eglQueryString(dpy, EGL_EXTENSIONS);
    return exts && std::strstr(exts, name) != nullptr;
}

struct ContextAttempt {
    int major, minor;
    EGLint renderableBit;
};

// Newest GLES level first, down to the GLES2 floor.
constexpr ContextAttempt kAttempts[] = {
    {3, 2, EGL_OPENGL_ES3_BIT},
    {3, 1, EGL_OPENGL_ES3_BIT},
    {3, 0, EGL_OPENGL_ES3_BIT},
    {2, 0, EGL_OPENGL_ES2_BIT},
};

} // namespace

HeadlessContext::HeadlessContext(const GpuDevice& device) {
    // EGL_PLATFORM_DEVICE_EXT targets the chosen device explicitly.
    auto getPlatformDisplay = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (!getPlatformDisplay) {
        throw std::runtime_error(
            "EGL_EXT_platform_base (eglGetPlatformDisplayEXT) not available");
    }

    EGLDisplay dpy = getPlatformDisplay(
        EGL_PLATFORM_DEVICE_EXT, reinterpret_cast<EGLDeviceEXT>(device.handle), nullptr);
    if (dpy == EGL_NO_DISPLAY) fail("eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT)");

    EGLint major = 0, minor = 0;
    if (!eglInitialize(dpy, &major, &minor)) fail("eglInitialize");
    std::fprintf(stderr, "[davinci_render] device=%s EGL %d.%d\n",
                 device.describe().c_str(), major, minor);

    if (!hasExtension(dpy, "EGL_KHR_surfaceless_context")) {
        throw std::runtime_error(
            "EGL_KHR_surfaceless_context not supported on this device — a "
            "pbuffer-surface fallback would need to be added here");
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) fail("eglBindAPI");

    EGLContext ctx = EGL_NO_CONTEXT;
    GLApiVersion negotiated{};
    for (const auto& attempt : kAttempts) {
        const EGLint configAttribs[] = {
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, // config filter only; no surface is ever created
            EGL_RENDERABLE_TYPE, attempt.renderableBit,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_NONE,
        };
        EGLConfig config;
        EGLint numConfigs = 0;
        if (!eglChooseConfig(dpy, configAttribs, &config, 1, &numConfigs) || numConfigs == 0) {
            continue;
        }
        const EGLint contextAttribs[] = {
            EGL_CONTEXT_MAJOR_VERSION, attempt.major,
            EGL_CONTEXT_MINOR_VERSION, attempt.minor,
            EGL_NONE,
        };
        ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, contextAttribs);
        if (ctx != EGL_NO_CONTEXT) {
            negotiated = {true, attempt.major, attempt.minor};
            break;
        }
    }
    if (ctx == EGL_NO_CONTEXT) fail("eglCreateContext (all GLES version attempts exhausted)");

    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) fail("eglMakeCurrent");

    eglDisplay_ = dpy;
    eglContext_ = ctx;
    apiVersion_ = negotiated;
    glRenderer_ = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    glVendor_ = reinterpret_cast<const char*>(glGetString(GL_VENDOR));

    std::fprintf(stderr, "[davinci_render] negotiated %s, GL_RENDERER=%s GL_VENDOR=%s\n",
                 apiVersion_.toString().c_str(), glRenderer_.c_str(), glVendor_.c_str());
}

HeadlessContext::~HeadlessContext() {
    auto dpy = static_cast<EGLDisplay>(eglDisplay_);
    if (eglContext_) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(dpy, static_cast<EGLContext>(eglContext_));
    }
    if (dpy) eglTerminate(dpy);
}

void HeadlessContext::makeCurrent() {
    if (!eglMakeCurrent(static_cast<EGLDisplay>(eglDisplay_), EGL_NO_SURFACE, EGL_NO_SURFACE,
                         static_cast<EGLContext>(eglContext_))) {
        fail("eglMakeCurrent");
    }
}

void HeadlessContext::finish() {
    glFinish();
}

} // namespace davinci::render
