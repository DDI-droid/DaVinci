// #1 FFmpeg leg: libavcodec h264_nvenc/hevc_nvenc with settings matched to the direct low-latency config.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/opt.h>
}
#include "nvenc_util.h"
#include "scene.cuh"

#include <thread>

#define AVCK(x) do { int a_ = (x); if (a_ < 0) { char m_[128]; av_strerror(a_, m_, sizeof m_); std::fprintf(stderr, "%s:%d %s -> %s\n", __FILE__, __LINE__, #x, m_); std::exit(5); } } while (0)

int main(int argc, char** argv) {
    int w = argInt(argc, argv, "w", 1920), h = argInt(argc, argv, "h", 1080), fps = argInt(argc, argv, "fps", 60);
    bool hevc = argStr(argc, argv, "codec", "h264") == "hevc", nv12 = argStr(argc, argv, "fmt", "nv12") == "nv12";
    int br = argInt(argc, argv, "br", defaultBitrate(w, fps));
    int frames = argInt(argc, argv, "frames", 10000), warm = argInt(argc, argv, "warm", 120);
    bool pace = argInt(argc, argv, "pace", 1);
    int tbase = argInt(argc, argv, "tbase", 0);
    std::string out = argStr(argc, argv, "out", "");
    av_log_set_level(AV_LOG_ERROR);

    RTCK(cudaSetDevice(0));
    RTCK(cudaFree(0));
    CUcontext ctx;
    CUCK(cuCtxGetCurrent(&ctx));
    cudaStream_t st;
    RTCK(cudaStreamCreate(&st));

    AVBufferRef* dev = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_CUDA);
    auto* cd = static_cast<AVCUDADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(dev->data)->hwctx);
    cd->cuda_ctx = ctx;
    cd->stream = st;
    AVCK(av_hwdevice_ctx_init(dev));
    AVBufferRef* fr = av_hwframe_ctx_alloc(dev);
    auto* fc = reinterpret_cast<AVHWFramesContext*>(fr->data);
    fc->format = AV_PIX_FMT_CUDA;
    fc->sw_format = nv12 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_RGB0;
    fc->width = w; fc->height = h;
    AVCK(av_hwframe_ctx_init(fr));

    const AVCodec* codec = avcodec_find_encoder_by_name(hevc ? "hevc_nvenc" : "h264_nvenc");
    AVCodecContext* cc = avcodec_alloc_context3(codec);
    cc->width = w; cc->height = h;
    cc->time_base = AVRational{1, fps};
    cc->framerate = AVRational{fps, 1};
    cc->pix_fmt = AV_PIX_FMT_CUDA;
    cc->hw_frames_ctx = av_buffer_ref(fr);
    cc->bit_rate = br; cc->rc_max_rate = br; cc->rc_buffer_size = br / fps;
    cc->gop_size = fps;
    cc->max_b_frames = 0;
    AVDictionary* o = nullptr;
    av_dict_set(&o, "preset", "p1", 0);
    av_dict_set(&o, "tune", "ull", 0);
    av_dict_set(&o, "rc", "cbr", 0);
    av_dict_set(&o, "multipass", "disabled", 0);
    av_dict_set(&o, "zerolatency", "1", 0);
    av_dict_set(&o, "delay", "0", 0);
    av_dict_set(&o, "intra-refresh", "1", 0);
    AVCK(avcodec_open2(cc, codec, &o));
    if (av_dict_count(o)) std::fprintf(stderr, "unused options: %d\n", av_dict_count(o));

    AVFrame* f = av_frame_alloc();
    AVCK(av_hwframe_get_buffer(fr, f, 0));
    uint8_t* buf = f->data[0];
    size_t pitch = f->linesize[0];
    if (nv12 && f->data[1] != buf + pitch * h) { std::fprintf(stderr, "NV12 planes not contiguous\n"); return 6; }
    AVPacket* pkt = av_packet_alloc();

    std::vector<double> lat;
    std::vector<double> bytes;
    dim3 blk(32, 8);
    auto period = std::chrono::nanoseconds(1000000000LL / fps);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < warm + frames; ++i) {
        if (pace) std::this_thread::sleep_until(start + i * period);
        if (nv12) genNV12<<<grid2(w / 2, h / 2, blk), blk, 0, st>>>(buf, pitch, w, h, tbase + i);
        else genRGBA<<<grid2(w, h, blk), blk, 0, st>>>(buf, pitch, w, h, tbase + i);
        RTCK(cudaStreamSynchronize(st));
        f->pts = i;
        double t0 = nowMs();
        AVCK(avcodec_send_frame(cc, f));
        int got = avcodec_receive_packet(cc, pkt);
        double t1 = nowMs();
        if (got < 0) { std::fprintf(stderr, "no packet after frame %d (delay not zero)\n", i); return 7; }
        if (i >= warm) { lat.push_back(t1 - t0); bytes.push_back(pkt->size); }
        av_packet_unref(pkt);
    }
    double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    Stats L = stats(lat), B = stats(bytes);
    writeCols(out, {&lat, &bytes});
    std::printf("RESULT ffmpeg-%s %dx%d@%d codec=%s fmt=%s cfg=ll frames=%d pace=%d | lat_ms p50=%.3f p99=%.3f p999=%.3f max=%.3f mean=%.3f | bytes mean=%.0f p50=%.0f max=%.0f | wall_s=%.1f\n",
                av_version_info(), w, h, fps, hevc ? "hevc" : "h264", nv12 ? "nv12" : "rgba", frames, (int)pace,
                L.p50, L.p99, L.p999, L.max, L.mean, B.mean, B.p50, B.max, wall);
    avcodec_free_context(&cc);
    av_frame_free(&f);
    return 0;
}
