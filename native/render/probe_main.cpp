// headless_probe: exercises gpu_device + HeadlessContext + RenderTarget end to end.

#include "gpu_device.h"
#include "headless_context.h"
#include "render_target.h"

#include <GLES2/gl2.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace davinci::render;

namespace {

GLuint compileShader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        std::fprintf(stderr, "shader compile failed: %s\n", log);
        std::exit(1);
    }
    return s;
}

} // namespace

int main() {
    auto devices = enumerateGpuDevices();
    if (devices.empty()) {
        std::fprintf(stderr, "FAIL: no EGL devices enumerated (EGL_EXT_device_enumeration "
                              "unsupported or no devices present)\n");
        return 1;
    }
    std::printf("found %zu EGL device(s):\n", devices.size());
    for (const auto& d : devices) std::printf("  - %s\n", d.describe().c_str());

    std::string reason;
    GpuDevice chosen = pickBestGpuDevice(devices, &reason);
    std::printf("%s\n", reason.c_str());

    constexpr int W = 256, H = 256;
    HeadlessContext ctx(chosen);
    ctx.makeCurrent();
    RenderTarget target(W, H);
    target.bind();

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    static const char* vsSrc =
        "attribute vec2 pos;\n"
        "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
    static const char* fsSrc =
        "precision mediump float;\n"
        "void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }\n"; // solid green

    GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "pos");
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        std::fprintf(stderr, "link failed: %s\n", log);
        return 1;
    }

    // Triangle covers the left half of the viewport in clip space.
    const float verts[] = {-0.9f, -0.9f,  -0.1f, -0.9f,  -0.1f, 0.9f};
    glUseProgram(prog);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    ctx.finish();

    std::vector<uint8_t> pixels(static_cast<size_t>(W) * H * 4);
    target.readPixelsRGBA8(pixels.data());

    auto at = [&](int x, int y) {
        size_t i = (static_cast<size_t>(y) * W + x) * 4;
        return std::array<uint8_t, 4>{pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3]};
    };
    auto inside = at(W / 4, H / 2);       // expected: green (inside the triangle)
    auto outside = at(3 * W / 4, H / 2);  // expected: black (clear color, outside)

    bool insideOk = inside[0] == 0 && inside[1] == 255 && inside[2] == 0;
    bool outsideOk = outside[0] == 0 && outside[1] == 0 && outside[2] == 0;

    std::printf("api=%s renderer=%s vendor=%s\n",
                ctx.apiVersion().toString().c_str(), ctx.glRenderer(), ctx.glVendor());
    std::printf("inside=(%d,%d,%d,%d) outside=(%d,%d,%d,%d)\n",
                inside[0], inside[1], inside[2], inside[3],
                outside[0], outside[1], outside[2], outside[3]);

    if (insideOk && outsideOk) {
        std::printf("PASS: headless render produced the expected pixels\n");
        return 0;
    }
    std::printf("FAIL: rendered output did not match expectations\n");
    return 1;
}
