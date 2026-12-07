// #2a/#2c: GLES render -> CUDA-GL interop (map/unmap every frame) -> NVENC, three handoff variants.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#define GL_TIME_ELAPSED_EXT 0x88BF

#include "nvenc_util.h"
#include "scene.cuh"

#include <thread>

extern "C" CUresult cuGraphicsGLRegisterImage(CUgraphicsResource*, unsigned int, unsigned int, unsigned int);

static const char* kVS = R"(#version 320 es
void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); })";

// Same scene as scene.cuh plus a fixed 32-step ALU loop as the stand-in game workload.
static const char* kFS = R"(#version 320 es
precision highp float; precision highp int;
uniform float t; uniform vec2 res; out vec4 o;
uint hash2(uint x, uint y) { uint h = x * 374761393u + y * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return h ^ (h >> 16); }
void main() {
  vec2 p = floor(gl_FragCoord.xy); float fx = p.x + 3.0 * t, fy = p.y + 1.5 * t;
  float r = 128.0 + 90.0 * sin(fx * 0.013 + 0.7 * sin(fy * 0.011));
  float g = 128.0 + 90.0 * sin(fy * 0.017 + t * 0.04) * cos(fx * 0.007);
  float b = 60.0 + float(hash2(uint(p.x + 2.0 * t) >> 3, uint(p.y + t) >> 3) & 63u) + 0.25 * r;
  float acc = 0.0; for (int i = 0; i < 32; ++i) acc += sin(acc + p.x * 0.001 * float(i) + p.y * 0.0007);
  o = vec4(r / 255.0, g / 255.0, clamp(b / 255.0 + acc * 1e-4, 0.0, 1.0), 1.0);
})";

static GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, nullptr, log); std::fprintf(stderr, "shader: %s\n", log); std::exit(8); }
    return s;
}

static void eglInitDevice() {
    auto queryDevices = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    auto queryAttrib = (PFNEGLQUERYDEVICEATTRIBEXTPROC)eglGetProcAddress("eglQueryDeviceAttribEXT");
    auto getDisplay = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDeviceEXT devs[8]; EGLint n = 0;
    queryDevices(8, devs, &n);
    EGLDeviceEXT pick = nullptr;
    for (int i = 0; i < n && !pick; ++i) { EGLAttrib cu = -1; if (queryAttrib(devs[i], EGL_CUDA_DEVICE_NV, &cu) && cu == 0) pick = devs[i]; }
    if (!pick) { std::fprintf(stderr, "no EGL device for CUDA device 0\n"); std::exit(9); }
    EGLDisplay d = getDisplay(EGL_PLATFORM_DEVICE_EXT, pick, nullptr);
    EGLint ma, mi;
    if (!eglInitialize(d, &ma, &mi)) std::exit(9);
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig cfg; EGLint nc;
    eglChooseConfig(d, ca, &cfg, 1, &nc);
    EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
    if (c == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) { std::fprintf(stderr, "EGL context failed 0x%x\n", eglGetError()); std::exit(9); }
}

int main(int argc, char** argv) {
    EncCfg c;
    c.w = argInt(argc, argv, "w", 1920);
    c.h = argInt(argc, argv, "h", 1080);
    c.fps = argInt(argc, argv, "fps", 60);
    c.ll = true;
    c.bitrate = defaultBitrate(c.w, c.fps);
    std::string v = argStr(argc, argv, "variant", "a1");
    c.nv12 = v == "c";
    int frames = argInt(argc, argv, "frames", 5000), warm = argInt(argc, argv, "warm", 120), tbase = argInt(argc, argv, "tbase", 0);
    std::string out = argStr(argc, argv, "out", "");

    RTCK(cudaSetDevice(0));
    RTCK(cudaFree(0));
    CUcontext ctx;
    CUCK(cuCtxGetCurrent(&ctx));
    eglInitDevice();
    std::string ext = (const char*)glGetString(GL_EXTENSIONS);
    bool timer = ext.find("GL_EXT_disjoint_timer_query") != std::string::npos;

    GLuint prog = glCreateProgram();
    glAttachShader(prog, compile(GL_VERTEX_SHADER, kVS));
    glAttachShader(prog, compile(GL_FRAGMENT_SHADER, kFS));
    glLinkProgram(prog);
    glUseProgram(prog);
    GLint uT = glGetUniformLocation(prog, "t");
    GLuint tex, fbo, vao, q;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, c.w, c.h);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glViewport(0, 0, c.w, c.h);
    glGenQueries(1, &q);

    CUgraphicsResource res;
    CUCK(cuGraphicsGLRegisterImage(&res, tex, GL_TEXTURE_2D, CU_GRAPHICS_REGISTER_FLAGS_SURFACE_LDST));

    Nvenc e;
    e.open(ctx);
    e.init(c);
    uint8_t* lin = nullptr;
    size_t pitch = 0;
    NV_ENC_REGISTERED_PTR linReg = nullptr, arrReg = nullptr;
    CUarray regArr = nullptr;
    if (v != "a0") {
        RTCK(cudaMallocPitch((void**)&lin, &pitch, c.nv12 ? c.w : c.w * 4, c.nv12 ? c.h * 3 / 2 : c.h));
        linReg = e.reg(lin, NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR, (uint32_t)pitch);
    }
    cudaStream_t st;
    RTCK(cudaStreamCreate(&st));
    cudaEvent_t e0, e1;
    cudaEventCreate(&e0); cudaEventCreate(&e1);

    std::vector<double> e2e, glms, cudams, encms, mapms, handoff;
    int arrChanges = 0;
    dim3 blk(32, 8);
    auto period = std::chrono::nanoseconds(1000000000LL / c.fps);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < warm + frames; ++i) {
        std::this_thread::sleep_until(start + i * period);
        double t0 = nowMs();
        if (timer) glBeginQuery(GL_TIME_ELAPSED_EXT, q);
        glUniform1f(uT, (float)(tbase + i));
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (timer) glEndQuery(GL_TIME_ELAPSED_EXT);
        double m0 = nowMs();
        CUCK(cuGraphicsMapResources(1, &res, st));
        CUarray arr;
        CUCK(cuGraphicsSubResourceGetMappedArray(&arr, res, 0, 0));
        double mapCpu = nowMs() - m0, ready, tc;
        uint32_t bytes;
        RTCK(cudaEventRecord(e0, st));
        if (v == "a0") {
            if (arr != regArr) { if (arrReg) e.unreg(arrReg); arrReg = e.reg(arr, NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY, c.w * 4); if (regArr) ++arrChanges; regArr = arr; }
            RTCK(cudaEventRecord(e1, st));
            RTCK(cudaStreamSynchronize(st));
            tc = nowMs();
            bytes = e.encode(arrReg, c.w * 4, &ready);
            m0 = nowMs();
            CUCK(cuGraphicsUnmapResources(1, &res, st));
            mapCpu += nowMs() - m0;
        } else {
            if (arr != regArr) { if (regArr) ++arrChanges; regArr = arr; }
            if (v == "a1") {
                CUDA_MEMCPY2D cp{};
                cp.srcMemoryType = CU_MEMORYTYPE_ARRAY; cp.srcArray = arr;
                cp.dstMemoryType = CU_MEMORYTYPE_DEVICE; cp.dstDevice = (CUdeviceptr)lin; cp.dstPitch = pitch;
                cp.WidthInBytes = c.w * 4; cp.Height = c.h;
                CUCK(cuMemcpy2DAsync(&cp, st));
            } else {
                cudaResourceDesc rd{}; rd.resType = cudaResourceTypeArray; rd.res.array.array = (cudaArray_t)arr;
                cudaSurfaceObject_t so;
                RTCK(cudaCreateSurfaceObject(&so, &rd));
                rgbaSurfToNV12<<<grid2(c.w / 2, c.h / 2, blk), blk, 0, st>>>(so, lin, pitch, c.w, c.h, true);
                cudaDestroySurfaceObject(so);
            }
            RTCK(cudaEventRecord(e1, st));
            m0 = nowMs();
            CUCK(cuGraphicsUnmapResources(1, &res, st));
            mapCpu += nowMs() - m0;
            RTCK(cudaStreamSynchronize(st));
            tc = nowMs();
            bytes = e.encode(linReg, (uint32_t)pitch, &ready);
        }
        (void)bytes;
        GLuint ns = 0;
        if (timer) glGetQueryObjectuiv(q, GL_QUERY_RESULT, &ns);
        float cms = 0;
        cudaEventElapsedTime(&cms, e0, e1);
        if (i >= warm) { e2e.push_back(ready - t0); glms.push_back(ns / 1e6); cudams.push_back(cms); encms.push_back(ready - tc); mapms.push_back(mapCpu); handoff.push_back(tc - t0); }
    }
    writeCols(out, {&e2e, &glms, &cudams, &handoff, &mapms, &encms});
    Stats E = stats(e2e), G = stats(glms), C = stats(cudams), N = stats(encms), M = stats(mapms), H = stats(handoff);
    std::printf("RESULT gl-interop variant=%s %dx%d@%d frames=%d | e2e_wall p50=%.3f p99=%.3f max=%.3f | gl_gpu p50=%.3f p99=%.3f | cuda_gpu p50=%.3f p99=%.3f | submit->cuda_ready_wall p50=%.3f p99=%.3f | map+unmap_cpu p50=%.3f p99=%.3f | nvenc p50=%.3f p99=%.3f | array_changes=%d timer=%d gl=\"%s\"\n",
                v.c_str(), c.w, c.h, c.fps, frames, E.p50, E.p99, E.max, G.p50, G.p99, C.p50, C.p99, H.p50, H.p99, M.p50, M.p99, N.p50, N.p99, arrChanges, (int)timer,
                (const char*)glGetString(GL_RENDERER));
    return 0;
}
