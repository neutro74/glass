#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace glass {

struct OutputInfo {
    std::string name, description;
    int width = 0, height = 0, refreshMhz = 0, x = 0, y = 0;
    double scale = 1;
};

// One captured image, a dmabuf owned by Capture. Valid only during the callback.
struct DmabufFrame {
    int fd = -1;
    uint32_t width = 0, height = 0, format = 0, stride = 0, offset = 0;
    uint64_t modifier = 0, size = 0;
    std::string renderNode;
    // Set when the buffer lives in cached system RAM (udmabuf): the CPU can read it at memory speed.
    const uint8_t *cpu = nullptr;
    uint32_t generation = 0; // changes whenever the buffers are reallocated
    int64_t captureUs = 0;
};

struct CaptureConfig {
    std::string output; // empty = first output
    bool paintCursor = false;
    bool sysmem = true; // capture into system RAM when the encoder runs on another GPU
    int maxFps = 60;
};

class Capture {
public:
    using FrameFn = std::function<void(const DmabufFrame &)>;
    using IdleFn = std::function<void(const DmabufFrame *last)>;

    Capture();
    ~Capture();

    // Runs capture on its own thread until stop(). onIdle gets the last frame (still intact) every 20 ms without a new one.
    void start(CaptureConfig cfg, FrameFn onFrame, IdleFn onIdle);
    void stop();
    void reconfigure(CaptureConfig cfg);
    // Called on the capture thread just before the buffers handed out so far are freed.
    void onRelease(std::function<void()> fn) { onRelease_ = std::move(fn); }
    bool running() const { return running_; }

    static std::vector<OutputInfo> outputs();

private:
    void run();

    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> restart_{false};
    std::atomic<int> maxFps_{60};
    std::mutex mu_;
    CaptureConfig cfg_;
    FrameFn onFrame_;
    IdleFn onIdle_;
    std::function<void()> onRelease_;
};

} // namespace glass
