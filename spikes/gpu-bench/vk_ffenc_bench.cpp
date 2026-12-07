// #1 Vulkan Video leg: FFmpeg h264_vulkan/hevc_vulkan, send_frame -> packet latency, upload excluded from timing.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/opt.h>
}
#include <vulkan/vulkan.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define AVCK(x) do { int a_ = (x); if (a_ < 0) { char m_[128]; av_strerror(a_, m_, sizeof m_); std::printf("FAIL %s -> %s\n", #x, m_); std::exit(5); } } while (0)

static double nowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static int arg(int argc, char** argv, const char* k, int def) {
    for (int i = 1; i < argc; ++i) if (!std::strncmp(argv[i], k, std::strlen(k)) && argv[i][std::strlen(k)] == '=') return std::atoi(argv[i] + std::strlen(k) + 1);
    return def;
}
static uint32_t hash2(uint32_t x, uint32_t y) { uint32_t h = x * 374761393u + y * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return h ^ (h >> 16); }
static uint8_t sat(float v) { return (uint8_t)std::min(std::max(v, 0.f), 255.f); }

// Same scene as scene.cuh, generated on the CPU into a host NV12 frame.
static void fillNV12(AVFrame* f, int w, int h, int t) {
    for (int y = 0; y < h; y += 2)
        for (int x = 0; x < w; x += 2) {
            float su = 0, sv = 0;
            for (int dy = 0; dy < 2; ++dy)
                for (int dx = 0; dx < 2; ++dx) {
                    int px = x + dx, py = y + dy;
                    float fx = px + 3.0f * t, fy = py + 1.5f * t;
                    float r = 128.f + 90.f * std::sin(fx * 0.013f + 0.7f * std::sin(fy * 0.011f));
                    float g = 128.f + 90.f * std::sin(fy * 0.017f + t * 0.04f) * std::cos(fx * 0.007f);
                    float b = 60.f + (hash2((px + 2 * t) >> 3, (py + t) >> 3) & 63) + 0.25f * r;
                    int bx = (t * 7) % (w - 256), by = (t * 4) % (h - 256);
                    if (px >= bx && px < bx + 256 && py >= by && py < by + 256) { r = 255.f - r; g = 40.f; }
                    f->data[0][py * f->linesize[0] + px] = sat(16.f + 0.1826f * r + 0.6142f * g + 0.0620f * b);
                    su += 128.f - 0.1006f * r - 0.3386f * g + 0.4392f * b;
                    sv += 128.f + 0.4392f * r - 0.3989f * g - 0.0403f * b;
                }
            uint8_t* uv = f->data[1] + (y / 2) * f->linesize[1] + x;
            uv[0] = sat(su * 0.25f); uv[1] = sat(sv * 0.25f);
        }
}

int main(int argc, char** argv) {
    int w = arg(argc, argv, "w", 1920), h = arg(argc, argv, "h", 1080), fps = arg(argc, argv, "fps", 60);
    bool hevc = arg(argc, argv, "hevc", 0);
    int frames = arg(argc, argv, "frames", 10000), warm = arg(argc, argv, "warm", 120), K = 16;
    const char* out = nullptr;
    for (int i = 1; i < argc; ++i) if (!std::strncmp(argv[i], "out=", 4)) out = argv[i] + 4;
    int br = w >= 3840 ? 50000000 : w >= 2560 ? (fps > 60 ? 40000000 : 30000000) : 20000000;
    av_log_set_level(AV_LOG_ERROR);

    AVBufferRef* dev = nullptr;
    AVCK(av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_VULKAN, "0", nullptr, 0));
    auto* vkdev = static_cast<AVVulkanDeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(dev->data)->hwctx);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(vkdev->phys_dev, &props);
    AVBufferRef* fr = av_hwframe_ctx_alloc(dev);
    auto* fc = reinterpret_cast<AVHWFramesContext*>(fr->data);
    fc->format = AV_PIX_FMT_VULKAN; fc->sw_format = AV_PIX_FMT_NV12; fc->width = w; fc->height = h;
    AVCK(av_hwframe_ctx_init(fr));

    const AVCodec* codec = avcodec_find_encoder_by_name(hevc ? "hevc_vulkan" : "h264_vulkan");
    if (!codec) { std::printf("encoder not built\n"); return 1; }
    AVCodecContext* cc = avcodec_alloc_context3(codec);
    cc->width = w; cc->height = h;
    cc->time_base = AVRational{1, fps}; cc->framerate = AVRational{fps, 1};
    cc->pix_fmt = AV_PIX_FMT_VULKAN;
    cc->hw_frames_ctx = av_buffer_ref(fr);
    cc->bit_rate = br; cc->rc_max_rate = br; cc->rc_buffer_size = br / fps;
    cc->gop_size = 1 << 20;
    cc->max_b_frames = 0;
    // hints: 0 = none, 1 = tune ull, 2 = tune ull + usage stream + content rendered.
    int hints = arg(argc, argv, "hints", 1);
    AVDictionary* o = nullptr;
    av_dict_set(&o, "rc_mode", arg(argc, argv, "cbr", 1) ? "cbr" : "auto", 0);
    av_dict_set(&o, "async_depth", "1", 0);
    if (hints >= 1) av_dict_set(&o, "tune", "ull", 0);
    if (hints >= 2) { av_dict_set(&o, "usage", "stream", 0); av_dict_set(&o, "content", "rendered", 0); }
    if (arg(argc, argv, "verbose", 0)) av_log_set_level(AV_LOG_VERBOSE);
    AVCK(avcodec_open2(cc, codec, &o));
    av_log_set_level(AV_LOG_ERROR);
    if (av_dict_count(o)) std::printf("unused options: %d\n", av_dict_count(o));

    std::vector<AVFrame*> sw(K);
    for (int k = 0; k < K; ++k) {
        sw[k] = av_frame_alloc();
        sw[k]->format = AV_PIX_FMT_NV12; sw[k]->width = w; sw[k]->height = h;
        AVCK(av_frame_get_buffer(sw[k], 0));
        fillNV12(sw[k], w, h, k * 4);
    }
    AVPacket* pkt = av_packet_alloc();
    std::vector<double> lat, bytes;
    auto period = std::chrono::nanoseconds(1000000000LL / fps);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < warm + frames; ++i) {
        std::this_thread::sleep_until(start + i * period);
        AVFrame* hw = av_frame_alloc();
        AVCK(av_hwframe_get_buffer(fr, hw, 0));
        AVCK(av_hwframe_transfer_data(hw, sw[i % K], 0));
        auto* vf = reinterpret_cast<AVVkFrame*>(hw->data[0]);
        std::vector<VkSemaphore> sems;
        std::vector<uint64_t> vals;
        for (int p = 0; p < AV_NUM_DATA_POINTERS && vf->sem[p]; ++p) { sems.push_back(vf->sem[p]); vals.push_back(vf->sem_value[p]); }
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = (uint32_t)sems.size(); wi.pSemaphores = sems.data(); wi.pValues = vals.data();
        vkWaitSemaphores(vkdev->act_dev, &wi, UINT64_MAX);
        hw->pts = i;
        double t0 = nowMs();
        AVCK(avcodec_send_frame(cc, hw));
        int got;
        while ((got = avcodec_receive_packet(cc, pkt)) == AVERROR(EAGAIN)) {}
        double t1 = nowMs();
        AVCK(got);
        if (i >= warm) { lat.push_back(t1 - t0); bytes.push_back(pkt->size); }
        av_packet_unref(pkt);
        av_frame_free(&hw);
    }
    if (out) { FILE* f = std::fopen(out, "w"); for (size_t r = 0; r < lat.size(); ++r) std::fprintf(f, "%.4f %.0f\n", lat[r], bytes[r]); std::fclose(f); }
    auto pct = [](std::vector<double> v, double p) { std::sort(v.begin(), v.end()); return v[std::min(v.size() - 1, (size_t)(p * (v.size() - 1) + 0.5))]; };
    double mean = 0; for (double x : bytes) mean += x; mean /= bytes.size();
    std::printf("RESULT vulkan-video-%s dev=\"%s\" %dx%d@%d frames=%d | lat_ms p50=%.3f p99=%.3f p999=%.3f max=%.3f | bytes mean=%.0f max=%.0f\n",
                hevc ? "hevc" : "h264", props.deviceName, w, h, fps, frames, pct(lat, 0.5), pct(lat, 0.99), pct(lat, 0.999), pct(lat, 1.0), mean, pct(bytes, 1.0));
    avcodec_free_context(&cc);
    return 0;
}
