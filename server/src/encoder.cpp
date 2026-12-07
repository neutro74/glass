#include "encoder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/opt.h>
}

#include <dlfcn.h>
#include <drm_fourcc.h>
#include <unistd.h>

namespace glass {
namespace {

std::string averr(int e) {
    char b[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(e, b, sizeof b);
    return b;
}

AVPixelFormat swFormatFor(uint32_t drm) {
    switch (drm) {
    case DRM_FORMAT_XRGB8888: return AV_PIX_FMT_BGR0;
    case DRM_FORMAT_ARGB8888: return AV_PIX_FMT_BGRA;
    case DRM_FORMAT_XBGR8888: return AV_PIX_FMT_RGB0;
    case DRM_FORMAT_ABGR8888: return AV_PIX_FMT_RGBA;
    default: return AV_PIX_FMT_NONE;
    }
}

void freeDesc(void *, uint8_t *data) { av_free(data); }
void freeNothing(void *, uint8_t *) {}

// The few CUDA driver calls needed to pin capture memory, loaded from the NVIDIA driver.
namespace cu {
using Ctx = void *;
struct Api {
    int (*push)(Ctx) = nullptr;
    int (*pop)(Ctx *) = nullptr;
    int (*hostRegister)(void *, size_t, unsigned) = nullptr;
    int (*hostUnregister)(void *) = nullptr;
    int (*devicePointer)(uint64_t *, void *, unsigned) = nullptr;
    bool ok = false;
};
const Api &api() {
    static Api a = [] {
        Api a;
        void *h = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!h) return a;
        a.push = reinterpret_cast<int (*)(Ctx)>(dlsym(h, "cuCtxPushCurrent_v2"));
        a.pop = reinterpret_cast<int (*)(Ctx *)>(dlsym(h, "cuCtxPopCurrent_v2"));
        a.hostRegister = reinterpret_cast<int (*)(void *, size_t, unsigned)>(dlsym(h, "cuMemHostRegister_v2"));
        a.hostUnregister = reinterpret_cast<int (*)(void *)>(dlsym(h, "cuMemHostUnregister"));
        a.devicePointer = reinterpret_cast<int (*)(uint64_t *, void *, unsigned)>(dlsym(h, "cuMemHostGetDevicePointer_v2"));
        a.ok = a.push && a.pop && a.hostRegister && a.hostUnregister && a.devicePointer;
        return a;
    }();
    return a;
}
constexpr unsigned kDeviceMap = 0x02;
// Layout of AVCUDADeviceContext; its header is not shipped by every FFmpeg package.
struct DeviceContext {
    Ctx ctx;
};
} // namespace cu

bool vaapiH264Works(const char *node) {
    AVBufferRef *dev = nullptr;
    if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_VAAPI, node, nullptr, 0) < 0) return false;
    AVBufferRef *frames = av_hwframe_ctx_alloc(dev);
    auto *fc = reinterpret_cast<AVHWFramesContext *>(frames->data);
    fc->format = AV_PIX_FMT_VAAPI;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = fc->height = 256;
    bool ok = av_hwframe_ctx_init(frames) >= 0;
    if (ok) {
        auto *c = avcodec_alloc_context3(avcodec_find_encoder_by_name("h264_vaapi"));
        c->width = c->height = 256;
        c->pix_fmt = AV_PIX_FMT_VAAPI;
        c->time_base = {1, 60};
        c->hw_frames_ctx = av_buffer_ref(frames);
        ok = avcodec_open2(c, c->codec, nullptr) == 0;
        avcodec_free_context(&c);
    }
    av_buffer_unref(&frames);
    av_buffer_unref(&dev);
    return ok;
}

} // namespace

Encoder::Encoder(PacketFn fn) : onPacket_(std::move(fn)) { pkt_ = av_packet_alloc(); }

Encoder::~Encoder() {
    teardown();
    unpinAll();
    av_buffer_unref(&cudaFrames_);
    av_buffer_unref(&cuda_);
    av_packet_free(&pkt_);
    av_buffer_unref(&drmFrames_);
    av_buffer_unref(&vaapi_);
    av_buffer_unref(&drm_);
}

std::vector<std::string> Encoder::available() {
    av_log_set_level(AV_LOG_FATAL);
    std::vector<std::string> out;
    if (auto *codec = avcodec_find_encoder_by_name("h264_nvenc")) {
        // Opening a tiny session proves the driver and a free NVENC slot are there.
        auto *c = avcodec_alloc_context3(codec);
        c->width = c->height = 256;
        c->pix_fmt = AV_PIX_FMT_NV12;
        c->time_base = {1, 60};
        if (avcodec_open2(c, codec, nullptr) == 0) out.push_back("nvenc");
        avcodec_free_context(&c);
    }
    if (avcodec_find_encoder_by_name("h264_vaapi")) {
        for (auto node : {"/dev/dri/renderD128", "/dev/dri/renderD129", "/dev/dri/renderD130"}) {
            if (access(node, R_OK) == 0 && vaapiH264Works(node)) {
                out.push_back("vaapi");
                break;
            }
        }
    }
    av_log_set_level(AV_LOG_WARNING);
    return out;
}

void Encoder::configure(const EncoderConfig &cfg) {
    std::lock_guard lk(cfgMu_);
    pending_ = cfg;
    dirty_ = true;
}

EncoderStats Encoder::stats() {
    std::lock_guard lk(statsMu_);
    return {convert_.value, encodeT_.value, active_.backend,
            zeroCopy_ ? "pinned RAM" : direct_ ? "system memory" : "GPU convert", outW_, outH_};
}

void Encoder::release() {
    teardown();
    unpinAll();
}

bool Encoder::pin(const DmabufFrame &f, uint64_t &devPtr) {
    for (auto &[p, d] : pinned_)
        if (p == f.cpu) {
            devPtr = d;
            return true;
        }
    auto &api = cu::api();
    auto ctx = reinterpret_cast<cu::DeviceContext *>(reinterpret_cast<AVHWDeviceContext *>(cuda_->data)->hwctx)->ctx;
    cu::Ctx dummy;
    if (api.push(ctx) != 0) return false;
    int r1 = api.hostRegister(const_cast<uint8_t *>(f.cpu), f.size, cu::kDeviceMap);
    int r2 = r1 == 0 ? api.devicePointer(&devPtr, const_cast<uint8_t *>(f.cpu), 0) : -1;
    bool ok = r1 == 0 && r2 == 0;
    if (!ok) log("encoder", "cuMemHostRegister {} / device pointer {}", r1, r2);
    api.pop(&dummy);
    if (ok) pinned_.emplace_back(f.cpu, devPtr);
    return ok;
}

void Encoder::unpinAll() {
    if (pinned_.empty()) return;
    auto &api = cu::api();
    auto ctx = reinterpret_cast<cu::DeviceContext *>(reinterpret_cast<AVHWDeviceContext *>(cuda_->data)->hwctx)->ctx;
    cu::Ctx dummy;
    api.push(ctx);
    for (auto &[p, d] : pinned_) api.hostUnregister(const_cast<uint8_t *>(p));
    api.pop(&dummy);
    pinned_.clear();
}

void Encoder::teardown() {
    avcodec_free_context(&codec_);
    avfilter_graph_free(&graph_);
    src_ = sink_ = nullptr;
}

bool Encoder::ensureDevices(const DmabufFrame &f) {
    if (node_ != f.renderNode) {
        av_buffer_unref(&drmFrames_);
        av_buffer_unref(&vaapi_);
        av_buffer_unref(&drm_);
        int e = av_hwdevice_ctx_create(&drm_, AV_HWDEVICE_TYPE_DRM, f.renderNode.c_str(), nullptr, 0);
        if (e >= 0) e = av_hwdevice_ctx_create_derived(&vaapi_, AV_HWDEVICE_TYPE_VAAPI, drm_, 0);
        if (e < 0) {
            log("encoder", "VAAPI on {}: {}", f.renderNode, averr(e));
            av_buffer_unref(&drm_);
            return false;
        }
        node_ = f.renderNode;
        frameW_ = 0;
    }
    if (frameW_ != f.width || frameH_ != f.height || frameFormat_ != f.format) {
        av_buffer_unref(&drmFrames_);
        drmFrames_ = av_hwframe_ctx_alloc(drm_);
        auto *fc = reinterpret_cast<AVHWFramesContext *>(drmFrames_->data);
        fc->format = AV_PIX_FMT_DRM_PRIME;
        fc->sw_format = swFormatFor(f.format);
        fc->width = f.width;
        fc->height = f.height;
        if (av_hwframe_ctx_init(drmFrames_) < 0) {
            log("encoder", "DRM frames context failed");
            av_buffer_unref(&drmFrames_);
            return false;
        }
        frameW_ = f.width;
        frameH_ = f.height;
        frameFormat_ = f.format;
    }
    return true;
}

bool Encoder::buildGraph(const DmabufFrame &f, int w, int h, bool nvenc) {
    if (!ensureDevices(f)) return false;
    graph_ = avfilter_graph_alloc();
    src_ = avfilter_graph_alloc_filter(graph_, avfilter_get_by_name("buffer"), "in");
    auto *par = av_buffersrc_parameters_alloc();
    par->format = AV_PIX_FMT_DRM_PRIME;
    par->width = f.width;
    par->height = f.height;
    par->time_base = {1, 1000000};
    par->sample_aspect_ratio = {1, 1};
    par->hw_frames_ctx = drmFrames_;
    av_buffersrc_parameters_set(src_, par);
    av_free(par);
    sink_ = avfilter_graph_alloc_filter(graph_, avfilter_get_by_name("buffersink"), "out");
    if (avfilter_init_dict(src_, nullptr) < 0 || avfilter_init_dict(sink_, nullptr) < 0) {
        log("encoder", "buffer filters failed");
        return false;
    }

    std::string chain = std::format(
        "hwmap=mode=read:derive_device=vaapi,scale_vaapi=w={}:h={}:format=nv12:out_range=tv:out_color_matrix=bt709:"
        "out_color_primaries=bt709:out_color_transfer=bt709{}",
        w, h, nvenc ? ",hwdownload,format=nv12" : "");
    AVFilterInOut *outputs = avfilter_inout_alloc(), *inputs = avfilter_inout_alloc();
    outputs->name = av_strdup("in");
    outputs->filter_ctx = src_;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = sink_;
    int e = avfilter_graph_parse_ptr(graph_, chain.c_str(), &inputs, &outputs, nullptr);
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    if (e < 0 || (e = avfilter_graph_config(graph_, nullptr)) < 0) {
        log("encoder", "filter graph: {}", averr(e));
        return false;
    }
    return true;
}

bool Encoder::rebuild(const DmabufFrame &f) {
    teardown();
    {
        std::lock_guard lk(cfgMu_);
        active_ = pending_;
        dirty_ = false;
    }
    const auto &cfg = active_;

    // Even sizes only; keep the aspect when only the width is given.
    int w = cfg.width > 0 ? cfg.width : f.width;
    int h = cfg.height > 0 ? cfg.height : (cfg.width > 0 ? int(int64_t(f.height) * cfg.width / f.width) : f.height);
    w &= ~1;
    h &= ~1;
    bool nvenc = cfg.backend != "vaapi";
    direct_ = nvenc && f.cpu && w == int(f.width) && h == int(f.height);
    inCpu_ = f.cpu != nullptr;
    inW_ = f.width;
    inH_ = f.height;
    inFormat_ = f.format;
    inNode_ = f.renderNode;

    if (!direct_ && !buildGraph(f, w, h, nvenc)) return false;

    zeroCopy_ = false;
    if (direct_ && cu::api().ok) {
        if (!cuda_ && av_hwdevice_ctx_create(&cuda_, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) < 0) cuda_ = nullptr;
        uint64_t dev;
        if (!cuda_) log("encoder", "no CUDA device");
        else if (!pin(f, dev)) log("encoder", "could not pin capture memory for NVENC");
        if (cuda_ && pin(f, dev)) {
            av_buffer_unref(&cudaFrames_);
            cudaFrames_ = av_hwframe_ctx_alloc(cuda_);
            auto *fc = reinterpret_cast<AVHWFramesContext *>(cudaFrames_->data);
            fc->format = AV_PIX_FMT_CUDA;
            fc->sw_format = swFormatFor(f.format);
            fc->width = w;
            fc->height = h;
            zeroCopy_ = av_hwframe_ctx_init(cudaFrames_) >= 0;
        }
    }

    const AVCodec *codec = avcodec_find_encoder_by_name(nvenc ? "h264_nvenc" : "h264_vaapi");
    if (!codec) return false;
    codec_ = avcodec_alloc_context3(codec);
    codec_->width = w;
    codec_->height = h;
    codec_->time_base = {1, 1000000};
    codec_->framerate = {cfg.fps, 1};
    codec_->bit_rate = int64_t(cfg.bitrateKbps) * 1000;
    codec_->rc_max_rate = codec_->bit_rate;
    // Two frames of VBV: frames leave right away without starving keyframes.
    codec_->rc_buffer_size = int(codec_->bit_rate * 2 / std::max(1, cfg.fps));
    codec_->gop_size = std::max(1, cfg.fps) * 3600; // keyframes only on request or loss
    codec_->max_b_frames = 0;
    codec_->colorspace = AVCOL_SPC_BT709;
    codec_->color_primaries = AVCOL_PRI_BT709;
    codec_->color_trc = AVCOL_TRC_BT709;
    codec_->color_range = AVCOL_RANGE_MPEG;
    codec_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (nvenc) {
        // From system memory NVENC takes BGRx itself and converts on the GPU.
        codec_->pix_fmt = direct_ ? swFormatFor(f.format) : AV_PIX_FMT_NV12;
        if (zeroCopy_) {
            codec_->pix_fmt = AV_PIX_FMT_CUDA;
            codec_->hw_frames_ctx = av_buffer_ref(cudaFrames_);
        }
        av_opt_set(codec_->priv_data, "preset", "p1", 0);
        av_opt_set(codec_->priv_data, "tune", "ull", 0);
        av_opt_set(codec_->priv_data, "rc", "cbr", 0);
        av_opt_set_int(codec_->priv_data, "zerolatency", 1, 0);
        av_opt_set_int(codec_->priv_data, "delay", 0, 0);
        av_opt_set_int(codec_->priv_data, "forced-idr", 1, 0);
        av_opt_set_int(codec_->priv_data, "rc-lookahead", 0, 0);
        av_opt_set(codec_->priv_data, "profile", cfg.profile.c_str(), 0);
    } else {
        codec_->pix_fmt = AV_PIX_FMT_VAAPI;
        codec_->hw_frames_ctx = av_buffer_ref(av_buffersink_get_hw_frames_ctx(sink_));
        av_opt_set(codec_->priv_data, "rc_mode", "CBR", 0);
        av_opt_set_int(codec_->priv_data, "async_depth", 1, 0);
        av_opt_set(codec_->priv_data, "profile", cfg.profile == "baseline" ? "constrained_baseline" : cfg.profile.c_str(), 0);
    }
    int e = avcodec_open2(codec_, codec, nullptr);
    if (e < 0) {
        log("encoder", "{} open: {}", codec->name, averr(e));
        avcodec_free_context(&codec_);
        return false;
    }
    {
        std::lock_guard lk(statsMu_);
        outW_ = w;
        outH_ = h;
        convert_ = {};
        encodeT_ = {};
    }
    keyframe_ = true;
    log("encoder", "{} {}x{} -> {}x{} @{} {} kbps, {}", codec->name, f.width, f.height, w, h, cfg.fps, cfg.bitrateKbps,
        zeroCopy_ ? "zero-copy from pinned RAM" : direct_ ? "from system memory" : "GPU convert");
    return true;
}

void Encoder::encode(const DmabufFrame &f) {
    bool dirty;
    {
        std::lock_guard lk(cfgMu_);
        dirty = dirty_;
        // NVENC takes a new bitrate on the fly; anything else needs a new session.
        if (dirty && codec_ && active_.backend != "vaapi" && pending_.backend != "vaapi") {
            auto a = active_;
            a.bitrateKbps = pending_.bitrateKbps;
            if (a == pending_) {
                active_ = pending_;
                dirty_ = dirty = false;
                codec_->bit_rate = int64_t(active_.bitrateKbps) * 1000;
                codec_->rc_max_rate = codec_->bit_rate;
                codec_->rc_buffer_size = int(codec_->bit_rate * 2 / std::max(1, active_.fps));
            }
        }
    }
    if (dirty || !codec_ || f.width != inW_ || f.height != inH_ || f.format != inFormat_ || f.renderNode != inNode_ ||
        (f.cpu != nullptr) != inCpu_) {
        if (!rebuild(f)) {
            teardown();
            return;
        }
    }
    encodeFrame(f, f.captureUs);
}

void Encoder::idle(const DmabufFrame *last) {
    // A still screen sends no frames, so a keyframe asked for now is built from the last image.
    if (keyframe_ && last && codec_) encodeFrame(*last, nowUs());
}

void Encoder::encodeFrame(const DmabufFrame &f, int64_t captureUs) {
    int64_t start = monoUs();
    if (direct_) {
        AVFrame *in = av_frame_alloc();
        in->format = codec_->pix_fmt;
        in->width = f.width;
        in->height = f.height;
        in->data[0] = const_cast<uint8_t *>(f.cpu) + f.offset;
        in->linesize[0] = int(f.stride);
        if (zeroCopy_) {
            uint64_t dev;
            if (!pin(f, dev)) {
                av_frame_free(&in);
                return;
            }
            in->data[0] = reinterpret_cast<uint8_t *>(dev + f.offset);
            in->hw_frames_ctx = av_buffer_ref(cudaFrames_);
        }
        // NVENC keeps a reference to hardware frames; the memory itself belongs to Capture.
        in->buf[0] = av_buffer_create(in->data[0], 1, freeNothing, nullptr, 0);
        submit(in, captureUs, start, start);
        av_frame_free(&in);
        return;
    }

    auto *desc = static_cast<AVDRMFrameDescriptor *>(av_mallocz(sizeof(AVDRMFrameDescriptor)));
    desc->nb_objects = 1;
    desc->objects[0] = {f.fd, size_t(f.size), f.modifier};
    desc->nb_layers = 1;
    desc->layers[0].format = f.format;
    desc->layers[0].nb_planes = 1;
    desc->layers[0].planes[0] = {0, ptrdiff_t(f.offset), ptrdiff_t(f.stride)};

    AVFrame *in = av_frame_alloc();
    in->format = AV_PIX_FMT_DRM_PRIME;
    in->width = f.width;
    in->height = f.height;
    in->data[0] = reinterpret_cast<uint8_t *>(desc);
    in->buf[0] = av_buffer_create(in->data[0], sizeof(*desc), freeDesc, nullptr, 0);
    in->hw_frames_ctx = av_buffer_ref(drmFrames_);
    in->pts = captureUs;

    int e = av_buffersrc_add_frame_flags(src_, in, AV_BUFFERSRC_FLAG_KEEP_REF);
    av_frame_free(&in);
    if (e < 0) {
        log("encoder", "filter input: {}", averr(e));
        return;
    }
    AVFrame *out = av_frame_alloc();
    if (av_buffersink_get_frame(sink_, out) >= 0) submit(out, captureUs, start, monoUs());
    av_frame_free(&out);
}

void Encoder::submit(AVFrame *frame, int64_t captureUs, int64_t startUs, int64_t convertedUs) {
    int64_t pts = std::max(lastPts_ + 1, nowUs());
    lastPts_ = pts;
    frame->pts = pts;
    frame->pict_type = keyframe_.exchange(false) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    int e = avcodec_send_frame(codec_, frame);
    if (e < 0) {
        log("encoder", "send: {}", averr(e));
        return;
    }
    while (avcodec_receive_packet(codec_, pkt_) == 0) {
        int64_t done = monoUs();
        {
            std::lock_guard lk(statsMu_);
            convert_.add((convertedUs - startUs) / 1000.0);
            encodeT_.add((done - convertedUs) / 1000.0);
        }
        onPacket_({pkt_->data, size_t(pkt_->size), bool(pkt_->flags & AV_PKT_FLAG_KEY), captureUs, outW_, outH_});
        av_packet_unref(pkt_);
    }
}

} // namespace glass
