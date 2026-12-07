#include "capture.hpp"
#include "util.hpp"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <linux/dma-buf.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xf86drm.h>

#include <cstring>
#include <optional>

#include "ext-image-capture-source-v1.h"
#include "ext-image-copy-capture-v1.h"
#include "linux-dmabuf-v1.h"

namespace glass {
namespace {

struct Output {
    wl_output *wl = nullptr;
    OutputInfo info;
};

struct Wl {
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    std::vector<Output *> outputs;
    ext_output_image_capture_source_manager_v1 *sourceMgr = nullptr;
    ext_image_copy_capture_manager_v1 *copyMgr = nullptr;
    zwp_linux_dmabuf_v1 *dmabuf = nullptr;

    ~Wl() {
        for (auto *o : outputs) {
            wl_output_destroy(o->wl);
            delete o;
        }
        if (sourceMgr) ext_output_image_capture_source_manager_v1_destroy(sourceMgr);
        if (copyMgr) ext_image_copy_capture_manager_v1_destroy(copyMgr);
        if (dmabuf) zwp_linux_dmabuf_v1_destroy(dmabuf);
        if (registry) wl_registry_destroy(registry);
        if (display) wl_display_disconnect(display);
    }
};

void outGeometry(void *, wl_output *, int32_t x, int32_t y, int32_t, int32_t, int32_t, const char *, const char *, int32_t) {}
void outMode(void *d, wl_output *, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    auto *o = static_cast<Output *>(d);
    o->info.width = w;
    o->info.height = h;
    o->info.refreshMhz = refresh;
}
void outDone(void *, wl_output *) {}
void outScale(void *d, wl_output *, int32_t s) { static_cast<Output *>(d)->info.scale = s; }
void outName(void *d, wl_output *, const char *n) { static_cast<Output *>(d)->info.name = n; }
void outDesc(void *d, wl_output *, const char *n) { static_cast<Output *>(d)->info.description = n; }
const wl_output_listener outputListener{outGeometry, outMode, outDone, outScale, outName, outDesc};

void regGlobal(void *d, wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    auto *wl = static_cast<Wl *>(d);
    std::string_view i = iface;
    if (i == wl_output_interface.name && ver >= 4) {
        auto *o = new Output;
        o->wl = static_cast<wl_output *>(wl_registry_bind(r, name, &wl_output_interface, 4));
        wl_output_add_listener(o->wl, &outputListener, o);
        wl->outputs.push_back(o);
    } else if (i == ext_output_image_capture_source_manager_v1_interface.name) {
        wl->sourceMgr = static_cast<ext_output_image_capture_source_manager_v1 *>(
            wl_registry_bind(r, name, &ext_output_image_capture_source_manager_v1_interface, 1));
    } else if (i == ext_image_copy_capture_manager_v1_interface.name) {
        wl->copyMgr = static_cast<ext_image_copy_capture_manager_v1 *>(
            wl_registry_bind(r, name, &ext_image_copy_capture_manager_v1_interface, 1));
    } else if (i == zwp_linux_dmabuf_v1_interface.name && ver >= 3) {
        wl->dmabuf = static_cast<zwp_linux_dmabuf_v1 *>(
            wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, std::min(ver, 4u)));
    }
}
void regRemove(void *, wl_registry *, uint32_t) {}
const wl_registry_listener registryListener{regGlobal, regRemove};

bool connect(Wl &wl) {
    wl.display = wl_display_connect(nullptr);
    if (!wl.display) return false;
    wl.registry = wl_display_get_registry(wl.display);
    wl_registry_add_listener(wl.registry, &registryListener, &wl);
    wl_display_roundtrip(wl.display);
    wl_display_roundtrip(wl.display);
    return true;
}

// What the compositor allows for the session's buffers.
struct Constraints {
    uint32_t width = 0, height = 0;
    std::optional<dev_t> device;
    std::vector<std::pair<uint32_t, std::vector<uint64_t>>> formats;
    bool done = false, stopped = false;
};

void sBufferSize(void *d, ext_image_copy_capture_session_v1 *, uint32_t w, uint32_t h) {
    auto *c = static_cast<Constraints *>(d);
    c->width = w;
    c->height = h;
    c->formats.clear();
}
void sShmFormat(void *, ext_image_copy_capture_session_v1 *, uint32_t) {}
void sDevice(void *d, ext_image_copy_capture_session_v1 *, wl_array *a) {
    if (a->size >= sizeof(dev_t)) {
        dev_t dev;
        std::memcpy(&dev, a->data, sizeof(dev));
        static_cast<Constraints *>(d)->device = dev;
    }
}
void sFormat(void *d, ext_image_copy_capture_session_v1 *, uint32_t fmt, wl_array *mods) {
    std::vector<uint64_t> m(mods->size / sizeof(uint64_t));
    std::memcpy(m.data(), mods->data, m.size() * sizeof(uint64_t));
    static_cast<Constraints *>(d)->formats.emplace_back(fmt, std::move(m));
}
void sDone(void *d, ext_image_copy_capture_session_v1 *) { static_cast<Constraints *>(d)->done = true; }
void sStopped(void *d, ext_image_copy_capture_session_v1 *) { static_cast<Constraints *>(d)->stopped = true; }
const ext_image_copy_capture_session_v1_listener sessionListener{sBufferSize, sShmFormat, sDevice, sFormat, sDone, sStopped};

struct FrameState {
    bool ready = false, failed = false;
    uint32_t failReason = 0;
};
void fTransform(void *, ext_image_copy_capture_frame_v1 *, uint32_t) {}
void fDamage(void *, ext_image_copy_capture_frame_v1 *, int32_t, int32_t, int32_t, int32_t) {}
void fPresent(void *, ext_image_copy_capture_frame_v1 *, uint32_t, uint32_t, uint32_t) {}
void fReady(void *d, ext_image_copy_capture_frame_v1 *) { static_cast<FrameState *>(d)->ready = true; }
void fFailed(void *d, ext_image_copy_capture_frame_v1 *, uint32_t r) {
    auto *s = static_cast<FrameState *>(d);
    s->failed = true;
    s->failReason = r;
}
const ext_image_copy_capture_frame_v1_listener frameListener{fTransform, fDamage, fPresent, fReady, fFailed};

struct Buffer {
    gbm_bo *bo = nullptr;
    wl_buffer *wl = nullptr;
    int fd = -1, memfd = -1;
    void *map = nullptr;
    size_t mapSize = 0;
    DmabufFrame desc;
};

// A dmabuf over a memfd: the GPU copies the frame into ordinary cached RAM.
bool makeUdmabuf(Buffer &b, size_t size) {
    int dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (dev < 0) return false;
    size = (size + 4095) & ~size_t(4095);
    b.memfd = memfd_create("glass-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    bool ok = b.memfd >= 0 && ftruncate(b.memfd, size) == 0 && fcntl(b.memfd, F_ADD_SEALS, F_SEAL_SHRINK) == 0;
    if (ok) {
        udmabuf_create c{.memfd = uint32_t(b.memfd), .flags = UDMABUF_FLAGS_CLOEXEC, .offset = 0, .size = size};
        b.fd = ioctl(dev, UDMABUF_CREATE, &c);
        ok = b.fd >= 0;
    }
    if (ok) {
        b.map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, b.memfd, 0);
        ok = b.map != MAP_FAILED;
        if (!ok) b.map = nullptr;
        b.mapSize = size;
    }
    close(dev);
    if (!ok) {
        if (b.fd >= 0) close(b.fd);
        if (b.memfd >= 0) close(b.memfd);
        b.fd = b.memfd = -1;
    }
    return ok;
}

std::string renderNodeFor(dev_t dev) {
    drmDevicePtr d = nullptr;
    if (drmGetDeviceFromDevId(dev, 0, &d) != 0) return {};
    std::string node;
    if (d->available_nodes & (1 << DRM_NODE_RENDER)) node = d->nodes[DRM_NODE_RENDER];
    drmFreeDevice(&d);
    return node;
}

} // namespace

Capture::Capture() = default;
Capture::~Capture() { stop(); }

std::vector<OutputInfo> Capture::outputs() {
    Wl wl;
    std::vector<OutputInfo> out;
    if (!connect(wl)) return out;
    for (auto *o : wl.outputs) out.push_back(o->info);
    return out;
}

void Capture::start(CaptureConfig cfg, FrameFn onFrame, IdleFn onIdle) {
    stop();
    {
        std::lock_guard lk(mu_);
        cfg_ = std::move(cfg);
        maxFps_ = cfg_.maxFps;
    }
    onFrame_ = std::move(onFrame);
    onIdle_ = std::move(onIdle);
    running_ = true;
    thread_ = std::thread([this] { run(); });
}

void Capture::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

void Capture::reconfigure(CaptureConfig cfg) {
    std::lock_guard lk(mu_);
    bool sessionChange = cfg.output != cfg_.output || cfg.paintCursor != cfg_.paintCursor || cfg.sysmem != cfg_.sysmem;
    cfg_ = std::move(cfg);
    maxFps_ = cfg_.maxFps;
    if (sessionChange) restart_ = true;
}

void Capture::run() {
    static std::atomic<uint32_t> generations{0};
    Wl wl;
    if (!connect(wl) || !wl.sourceMgr || !wl.copyMgr || !wl.dmabuf) {
        log("capture", "compositor lacks ext-image-copy-capture or linux-dmabuf");
        running_ = false;
        return;
    }

    while (running_) {
        CaptureConfig cfg;
        {
            std::lock_guard lk(mu_);
            cfg = cfg_;
        }
        restart_ = false;

        Output *output = wl.outputs.empty() ? nullptr : wl.outputs.front();
        for (auto *o : wl.outputs)
            if (o->info.name == cfg.output) output = o;
        if (!output) {
            log("capture", "no outputs");
            running_ = false;
            return;
        }

        auto *source = ext_output_image_capture_source_manager_v1_create_source(wl.sourceMgr, output->wl);
        Constraints cons;
        auto *session = ext_image_copy_capture_manager_v1_create_session(
            wl.copyMgr, source, cfg.paintCursor ? EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0);
        ext_image_copy_capture_session_v1_add_listener(session, &sessionListener, &cons);
        while (!cons.done && !cons.stopped && wl_display_dispatch(wl.display) >= 0) {}

        // XRGB8888 is what the compositor scans out; linear keeps the import trivial for any encoder.
        uint32_t format = 0;
        std::vector<uint64_t> mods;
        for (auto &[f, m] : cons.formats) {
            if (f == DRM_FORMAT_XRGB8888 || (f == DRM_FORMAT_ARGB8888 && !format)) {
                format = f;
                mods = m;
            }
        }
        std::string node = cons.device ? renderNodeFor(*cons.device) : "";
        int drmFd = node.empty() ? -1 : open(node.c_str(), O_RDWR | O_CLOEXEC);
        gbm_device *gbm = drmFd >= 0 ? gbm_create_device(drmFd) : nullptr;
        if (cons.stopped || !format || !gbm) {
            log("capture", "cannot set up capture (format {:#x}, node '{}')", format, node);
            if (gbm) gbm_device_destroy(gbm);
            if (drmFd >= 0) close(drmFd);
            ext_image_copy_capture_session_v1_destroy(session);
            ext_image_capture_source_v1_destroy(source);
            running_ = false;
            return;
        }
        std::vector<uint64_t> want;
        for (auto m : mods)
            if (m == DRM_FORMAT_MOD_LINEAR) want = {m};
        if (want.empty()) want = mods;

        bool linear = want.size() == 1 && want[0] == DRM_FORMAT_MOD_LINEAR;
        uint32_t generation = ++generations;
        constexpr int kBuffers = 3;
        Buffer bufs[kBuffers];
        bool ok = true, sysmem = false;
        for (auto &b : bufs) {
            uint64_t mod;
            uint32_t stride, offset = 0;
            // Pitch aligned to 256 bytes, which every GPU's linear import accepts.
            uint32_t sysStride = (cons.width * 4 + 255) & ~255u;
            if (cfg.sysmem && linear && makeUdmabuf(b, size_t(sysStride) * cons.height)) {
                mod = DRM_FORMAT_MOD_LINEAR;
                stride = sysStride;
                sysmem = true;
            } else {
                b.bo = want.empty() ? gbm_bo_create(gbm, cons.width, cons.height, format, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR)
                                    : gbm_bo_create_with_modifiers2(gbm, cons.width, cons.height, format, want.data(), want.size(), GBM_BO_USE_RENDERING);
                if (!b.bo || gbm_bo_get_plane_count(b.bo) != 1) {
                    ok = false;
                    break;
                }
                b.fd = gbm_bo_get_fd(b.bo);
                mod = gbm_bo_get_modifier(b.bo);
                stride = gbm_bo_get_stride_for_plane(b.bo, 0);
                offset = gbm_bo_get_offset(b.bo, 0);
            }
            auto *params = zwp_linux_dmabuf_v1_create_params(wl.dmabuf);
            zwp_linux_buffer_params_v1_add(params, b.fd, 0, offset, stride, mod >> 32, mod & 0xffffffff);
            b.wl = zwp_linux_buffer_params_v1_create_immed(params, cons.width, cons.height, format, 0);
            zwp_linux_buffer_params_v1_destroy(params);
            b.desc = {.fd = b.fd, .width = cons.width, .height = cons.height, .format = format, .stride = stride,
                      .offset = offset, .modifier = mod, .size = uint64_t(lseek(b.fd, 0, SEEK_END)), .renderNode = node,
                      .cpu = static_cast<const uint8_t *>(b.map), .generation = generation};
        }
        log("capture", "{} {}x{} on {}, {}", output->info.name, cons.width, cons.height, node,
            sysmem ? "system memory" : std::format("modifier {:#x}", want.empty() ? 0 : want[0]));

        int cur = 0;
        FrameState fs;
        ext_image_copy_capture_frame_v1 *frame = nullptr;
        auto request = [&] {
            fs = {};
            frame = ext_image_copy_capture_session_v1_create_frame(session);
            ext_image_copy_capture_frame_v1_add_listener(frame, &frameListener, &fs);
            ext_image_copy_capture_frame_v1_attach_buffer(frame, bufs[cur].wl);
            ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, cons.width, cons.height);
            ext_image_copy_capture_frame_v1_capture(frame);
            wl_display_flush(wl.display);
        };

        int64_t lastReady = 0, lastIdle = monoUs(), requestAt = 0;
        int lastBuf = -1;
        if (ok) request();
        int fd = wl_display_get_fd(wl.display);
        while (ok && running_ && !restart_ && !cons.stopped) {
            int64_t now = monoUs();
            int timeout = 20;
            if (!frame && requestAt) timeout = std::clamp(int((requestAt - now + 999) / 1000), 0, 20);

            while (wl_display_prepare_read(wl.display) != 0) wl_display_dispatch_pending(wl.display);
            wl_display_flush(wl.display);
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, timeout) > 0) {
                wl_display_read_events(wl.display);
            } else {
                wl_display_cancel_read(wl.display);
            }
            wl_display_dispatch_pending(wl.display);
            now = monoUs();

            if (frame && fs.ready) {
                ext_image_copy_capture_frame_v1_destroy(frame);
                frame = nullptr;
                DmabufFrame f = bufs[cur].desc;
                f.captureUs = nowUs();
                if (f.cpu) {
                    // Waits for the compositor's copy to land and makes it visible to the CPU.
                    dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
                    ioctl(f.fd, DMA_BUF_IOCTL_SYNC, &sync);
                }
                int interval = 1'000'000 / std::max(1, maxFps_.load());
                lastReady = now;
                // Ask early so the next compositor frame after the interval is the one we get.
                requestAt = lastReady + std::max(0, interval - 4000);
                lastBuf = cur;
                cur = (cur + 1) % kBuffers;
                if (onFrame_) onFrame_(f);
                if (f.cpu) {
                    dma_buf_sync sync{DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
                    ioctl(f.fd, DMA_BUF_IOCTL_SYNC, &sync);
                }
                lastIdle = monoUs();
            } else if (frame && fs.failed) {
                ext_image_copy_capture_frame_v1_destroy(frame);
                frame = nullptr;
                if (fs.failReason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS ||
                    fs.failReason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) {
                    restart_ = true;
                    break;
                }
                requestAt = now + 5000;
            }
            if (!frame && now >= requestAt) request();
            if (now - lastIdle > 20'000) {
                lastIdle = now;
                if (onIdle_) onIdle_(lastBuf >= 0 ? &bufs[lastBuf].desc : nullptr);
            }
        }

        if (frame) ext_image_copy_capture_frame_v1_destroy(frame);
        if (onRelease_) onRelease_();
        for (auto &b : bufs) {
            if (b.wl) wl_buffer_destroy(b.wl);
            if (b.fd >= 0) close(b.fd);
            if (b.map) munmap(b.map, b.mapSize);
            if (b.memfd >= 0) close(b.memfd);
            if (b.bo) gbm_bo_destroy(b.bo);
        }
        ext_image_copy_capture_session_v1_destroy(session);
        ext_image_capture_source_v1_destroy(source);
        wl_display_roundtrip(wl.display);
        gbm_device_destroy(gbm);
        close(drmFd);
        if (!ok) {
            log("capture", "buffer allocation failed");
            running_ = false;
        }
    }
}

} // namespace glass
