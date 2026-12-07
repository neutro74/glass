#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct pw_thread_loop;
struct pw_stream;
struct OpusEncoder;

namespace glass {

// Captures whatever the PC plays (the default sink's monitor) and encodes it as Opus.
class Audio {
public:
    using PacketFn = std::function<void(const uint8_t *data, size_t size, uint32_t samples, int64_t captureUs)>;

    Audio();
    ~Audio();
    bool start(PacketFn fn);
    void stop();
    void setBitrate(int kbps);
    bool running() const { return running_; }
    std::string sinkName();

    static constexpr int kRate = 48000, kChannels = 2, kFrame = 480; // 10 ms

    void process(); // PipeWire data thread

private:
    pw_thread_loop *loop_ = nullptr;
    pw_stream *stream_ = nullptr;
    OpusEncoder *opus_ = nullptr;
    PacketFn onPacket_;
    std::vector<float> pending_;
    std::atomic<int> bitrate_{128}, applied_{0};
    std::atomic<bool> running_{false};
    uint8_t out_[4000];
};

} // namespace glass
