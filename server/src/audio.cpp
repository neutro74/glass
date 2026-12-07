#include "audio.hpp"
#include "util.hpp"

#include <opus/opus.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <cstdio>
#include <memory>

namespace glass {
namespace {

void onProcess(void *d) { static_cast<Audio *>(d)->process(); }

const pw_stream_events streamEvents = [] {
    pw_stream_events e{};
    e.version = PW_VERSION_STREAM_EVENTS;
    e.process = onProcess;
    return e;
}();

} // namespace

Audio::Audio() { pw_init(nullptr, nullptr); }
Audio::~Audio() { stop(); }

bool Audio::start(PacketFn fn) {
    stop();
    onPacket_ = std::move(fn);
    int err = 0;
    // Restricted low-delay is CELT only: 2.5 ms of algorithmic delay instead of 6.5.
    opus_ = opus_encoder_create(kRate, kChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    if (!opus_) return false;
    opus_encoder_ctl(opus_, OPUS_SET_COMPLEXITY(8));
    applied_ = 0;

    loop_ = pw_thread_loop_new("glass-audio", nullptr);
    auto *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Music",
                                    PW_KEY_STREAM_CAPTURE_SINK, "true", PW_KEY_NODE_NAME, "glass-capture",
                                    PW_KEY_NODE_DESCRIPTION, "Glass remote audio", PW_KEY_NODE_LATENCY, "240/48000",
                                    PW_KEY_NODE_DONT_RECONNECT, "false", nullptr);
    stream_ = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), "glass-capture", props, &streamEvents, this);

    uint8_t buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = kRate;
    info.channels = kChannels;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod *params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};

    pw_thread_loop_lock(loop_);
    int r = pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                              pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
                              params, 1);
    pw_thread_loop_unlock(loop_);
    if (r < 0 || pw_thread_loop_start(loop_) < 0) {
        log("audio", "PipeWire stream failed");
        stop();
        return false;
    }
    running_ = true;
    return true;
}

void Audio::stop() {
    running_ = false;
    if (loop_) pw_thread_loop_stop(loop_);
    if (stream_) pw_stream_destroy(stream_);
    if (loop_) pw_thread_loop_destroy(loop_);
    if (opus_) opus_encoder_destroy(opus_);
    stream_ = nullptr;
    loop_ = nullptr;
    opus_ = nullptr;
    pending_.clear();
}

void Audio::setBitrate(int kbps) { bitrate_ = std::clamp(kbps, 32, 510); }

void Audio::process() {
    pw_buffer *b = pw_stream_dequeue_buffer(stream_);
    if (!b) return;
    int64_t now = nowUs();
    spa_buffer *buf = b->buffer;
    if (buf->datas[0].data) {
        auto *d = &buf->datas[0];
        uint32_t offset = std::min(d->chunk->offset, d->maxsize);
        uint32_t size = std::min(d->chunk->size, d->maxsize - offset);
        auto *samples = reinterpret_cast<const float *>(static_cast<uint8_t *>(d->data) + offset);
        pending_.insert(pending_.end(), samples, samples + size / sizeof(float));
    }
    pw_stream_queue_buffer(stream_, b);

    if (applied_ != bitrate_) {
        applied_ = bitrate_.load();
        opus_encoder_ctl(opus_, OPUS_SET_BITRATE(applied_ * 1000));
    }
    size_t frame = kFrame * kChannels, used = 0;
    // The newest sample was captured "now"; earlier frames are older by what follows them.
    while (pending_.size() - used >= frame) {
        int64_t age = int64_t(pending_.size() - used) / kChannels * 1'000'000 / kRate;
        int n = opus_encode_float(opus_, pending_.data() + used, kFrame, out_, sizeof out_);
        used += frame;
        if (n > 0 && onPacket_) onPacket_(out_, size_t(n), kFrame, now - age);
    }
    pending_.erase(pending_.begin(), pending_.begin() + used);
}

std::string Audio::sinkName() {
    std::string name;
    if (FILE *p = popen("pactl get-default-sink 2>/dev/null", "r")) {
        char line[256];
        if (fgets(line, sizeof line, p)) name = line;
        pclose(p);
    }
    while (!name.empty() && (name.back() == '\n' || name.back() == ' ')) name.pop_back();
    return name;
}

} // namespace glass
