#pragma once
#include "capture.hpp"
#include "util.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct AVBufferRef;
struct AVCodecContext;
struct AVFilterGraph;
struct AVFilterContext;
struct AVFrame;
struct AVPacket;

namespace glass {

struct EncoderConfig {
    std::string backend = "nvenc"; // nvenc | vaapi
    int width = 0, height = 0;     // 0 = capture size
    int fps = 60;
    int bitrateKbps = 20000;
    std::string profile = "high"; // high | main | baseline

    bool operator==(const EncoderConfig &) const = default;
};

struct EncodedPacket {
    const uint8_t *data;
    size_t size;
    bool key;
    int64_t captureUs;
    int width, height;
};

struct EncoderStats {
    double convertMs = 0, encodeMs = 0;
    std::string backend, path;
    int width = 0, height = 0;
};

class Encoder {
public:
    using PacketFn = std::function<void(const EncodedPacket &)>;

    explicit Encoder(PacketFn fn);
    ~Encoder();

    void configure(const EncoderConfig &cfg);
    void requestKeyframe() { keyframe_ = true; }
    // Capture thread only.
    void encode(const DmabufFrame &f);
    void idle(const DmabufFrame *last);
    // The capture buffers are about to go away: drop everything that points into them.
    void release();
    EncoderStats stats();

    static std::vector<std::string> available();

private:
    bool rebuild(const DmabufFrame &f);
    bool ensureDevices(const DmabufFrame &f);
    bool buildGraph(const DmabufFrame &f, int w, int h, bool nvenc);
    void teardown();
    void submit(AVFrame *frame, int64_t captureUs, int64_t startUs, int64_t convertedUs);
    void encodeFrame(const DmabufFrame &f, int64_t captureUs);

    PacketFn onPacket_;
    std::mutex cfgMu_;
    EncoderConfig pending_, active_;
    bool dirty_ = true;
    std::atomic<bool> keyframe_{true};

    std::string node_, inNode_;
    uint32_t inW_ = 0, inH_ = 0, inFormat_ = 0;
    uint32_t frameW_ = 0, frameH_ = 0, frameFormat_ = 0;
    bool inCpu_ = false;
    int outW_ = 0, outH_ = 0;
    AVBufferRef *vaapi_ = nullptr, *drm_ = nullptr, *drmFrames_ = nullptr;
    AVFilterGraph *graph_ = nullptr;
    AVFilterContext *src_ = nullptr, *sink_ = nullptr;
    AVCodecContext *codec_ = nullptr;
    AVPacket *pkt_ = nullptr;
    bool direct_ = false;   // system-memory frame straight into NVENC
    bool zeroCopy_ = false; // ...read by NVENC over PCIe from pinned RAM, no copy at all
    AVBufferRef *cuda_ = nullptr, *cudaFrames_ = nullptr;
    std::vector<std::pair<const uint8_t *, uint64_t>> pinned_;
    bool pin(const DmabufFrame &f, uint64_t &devPtr);
    void unpinAll();
    int64_t lastPts_ = 0;

    std::mutex statsMu_;
    Avg convert_, encodeT_;
};

} // namespace glass
