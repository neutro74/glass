// Captures the screen for a few seconds with each encoder and prints per-stage timings.
#include "capture.hpp"
#include "encoder.hpp"

#include <cstdio>
#include <thread>

using namespace glass;

int main(int argc, char **argv) {
    int seconds = argc > 1 ? std::atoi(argv[1]) : 4;
    int fps = argc > 2 ? std::atoi(argv[2]) : 120;
    for (auto &backend : Encoder::available())
    for (bool sysmem : {true, false}) {
        int frames = 0, keys = 0;
        size_t bytes = 0;
        Avg total;
        FILE *out = std::fopen(std::format("/tmp/glass-bench-{}.h264", backend).c_str(), "wb");
        Encoder enc([&](const EncodedPacket &p) {
            frames++;
            keys += p.key;
            bytes += p.size;
            total.add((nowUs() - p.captureUs) / 1000.0);
            if (out) std::fwrite(p.data, 1, p.size, out);
        });
        enc.configure({.backend = backend, .fps = fps, .bitrateKbps = 20000});
        Capture cap;
        cap.onRelease([&] { enc.release(); });
        cap.start({.sysmem = sysmem, .maxFps = fps}, [&](const DmabufFrame &f) { enc.encode(f); }, [&](const DmabufFrame *l) { enc.idle(l); });
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        cap.stop();
        if (out) std::fclose(out);
        auto s = enc.stats();
        std::printf("%-6s %-14s %dx%d  frames %d (%.0f fps, %d key)  convert %.2f ms  encode %.2f ms  capture->packet %.2f ms  %.1f Mbps\n",
                    backend.c_str(), s.path.c_str(), s.width, s.height, frames, frames / double(seconds), keys, s.convertMs, s.encodeMs,
                    total.value, bytes * 8 / 1e6 / seconds);
    }
}
