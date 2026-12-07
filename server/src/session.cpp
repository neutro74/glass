#include "session.hpp"
#include "sysinfo.hpp"
#include "util.hpp"

#include <linux/input-event-codes.h>

#include <cstdio>
#include <cstring>

namespace glass {
namespace {

constexpr const char *kVersion = "0.1.0";
constexpr int kPlayoutDelayExt = 6;
constexpr const char *kPlayoutDelayUri = "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay";
constexpr int kPtHigh = 96, kPtBaseline = 97, kPtMain = 98, kPtOpus = 111;

std::string candidateType(const rtc::Candidate &c) {
    switch (c.type()) {
    case rtc::Candidate::Type::Host: return "host";
    case rtc::Candidate::Type::ServerReflexive: return "srflx";
    case rtc::Candidate::Type::PeerReflexive: return "prflx";
    case rtc::Candidate::Type::Relayed: return "relay";
    default: return "unknown";
    }
}

std::string stateName(rtc::PeerConnection::State s) {
    switch (s) {
    case rtc::PeerConnection::State::New: return "new";
    case rtc::PeerConnection::State::Connecting: return "connecting";
    case rtc::PeerConnection::State::Connected: return "connected";
    case rtc::PeerConnection::State::Disconnected: return "disconnected";
    case rtc::PeerConnection::State::Failed: return "failed";
    case rtc::PeerConnection::State::Closed: return "closed";
    }
    return "unknown";
}

bool equalConstantTime(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); i++) diff |= a[i] ^ b[i];
    return diff == 0;
}

void setClipboard(const std::string &text) {
    if (FILE *p = popen("wl-copy 2>/dev/null", "w")) {
        fwrite(text.data(), 1, text.size(), p);
        pclose(p);
    }
}

std::string getClipboard() {
    std::string out;
    if (FILE *p = popen("wl-paste --no-newline --type text 2>/dev/null", "r")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, p)) > 0 && out.size() < (1 << 20)) out.append(buf, n);
        pclose(p);
    }
    return out;
}

} // namespace

Session::Session(Host &host, std::shared_ptr<rtc::WebSocket> ws, int id) : id(id), host_(host), ws_(std::move(ws)) {}

void Session::attach() {
    std::weak_ptr<Session> weak = shared_from_this();
    ws_->onMessage([weak](rtc::message_variant data) {
        auto self = weak.lock();
        if (!self) return;
        if (auto *text = std::get_if<std::string>(&data)) self->onText(*text);
        else if (auto *bin = std::get_if<rtc::binary>(&data)) self->onBinary(*bin);
    });
    ws_->onClosed([weak, &host = host_] {
        if (auto self = weak.lock()) {
            self->stopMedia();
            host.removeSession(self.get());
        }
    });
}

void Session::send(const json &j) {
    try {
        if (ws_ && ws_->isOpen()) ws_->send(j.dump());
    } catch (...) {
    }
}

void Session::close(const std::string &reason) {
    send({{"t", "bye"}, {"reason", reason}});
    stopMedia();
    if (ws_) ws_->close();
}

void Session::onText(const std::string &text) {
    json msg = json::parse(text, nullptr, false);
    if (!msg.is_object()) return;
    std::string t = msg.value("t", "");

    if (!authed) {
        if (t == "auth" && host_.checkKey(msg.value("key", ""))) {
            authed = true;
            send(host_.hello());
        } else {
            send({{"t", "error"}, {"code", "auth"}, {"message", "Wrong key"}});
            ws_->close();
        }
        return;
    }

    if (t == "start") {
        stopMedia();
        transport_ = msg.value("transport", "webrtc");
        json settings = msg.value("settings", json::object());
        if (transport_ == "ws") {
            settings["profile"] = "high";
            startWebSocket();
            host_.startStreaming(shared_from_this(), settings);
        } else {
            startWebRtc();
            host_.applySettings(settings);
        }
    } else if (t == "answer" && pc_) {
        pc_->setRemoteDescription(rtc::Description(msg.value("sdp", ""), "answer"));
        // The answer keeps the H.264 profiles the browser can decode; take the best one it kept.
        std::vector<int> accepted;
        bool playoutDelay = false;
        if (auto remote = pc_->remoteDescription()) {
            for (int i = 0; i < remote->mediaCount(); i++) {
                auto m = remote->media(i);
                auto *media = std::get_if<rtc::Description::Media *>(&m);
                if (!media || (*media)->type() != "video") continue;
                accepted = (*media)->payloadTypes();
                for (int id : (*media)->extIds())
                    if (auto *ext = (*media)->extMap(id); ext && ext->uri == kPlayoutDelayUri) playoutDelay = true;
            }
        }
        auto has = [&](int pt) { return std::find(accepted.begin(), accepted.end(), pt) != accepted.end(); };
        int pt = has(kPtHigh) ? kPtHigh : has(kPtMain) ? kPtMain : kPtBaseline;
        videoRtp_->payloadType = pt;
        if (!playoutDelay) videoRtp_->playoutDelayId = 0;
        host_.setProfile(pt == kPtHigh ? "high" : pt == kPtMain ? "main" : "baseline");
        host_.startStreaming(shared_from_this(), json::object());
    } else if (t == "cand" && pc_) {
        try {
            pc_->addRemoteCandidate(rtc::Candidate(msg.value("cand", ""), msg.value("mid", "")));
        } catch (...) {
        }
    } else if (t == "settings") {
        host_.applySettings(msg.value("settings", json::object()));
    } else if (t == "key") {
        needKey_ = true;
        host_.requestKeyframe();
    } else if (t == "ping") {
        send({{"t", "pong"}, {"c", msg["c"]}, {"s", nowUs()}});
    } else if (t == "input" && msg.contains("e")) {
        onInput(msg["e"]);
    } else if (t == "clip-set") {
        setClipboard(msg.value("text", ""));
    } else if (t == "clip-get") {
        send({{"t", "clip"}, {"text", getClipboard()}});
    } else if (t == "stop") {
        stopMedia();
        host_.stopStreaming(this);
    }
}

void Session::onBinary(const rtc::binary &) {}

void Session::onInput(const json &e) {
    static const bool debug = std::getenv("GLASS_DEBUG") != nullptr;
    if (debug) log("input", "{}", e.dump());
    if (!e.is_array() || e.empty() || !e[0].is_string()) return;
    auto &in = host_.input();
    const std::string k = e[0];
    auto num = [&](size_t i) { return i < e.size() && e[i].is_number() ? e[i].get<double>() : 0.0; };
    if (k == "m") in.moveTo(num(1), num(2));
    else if (k == "r") in.moveBy(num(1), num(2));
    else if (k == "b") {
        static constexpr int buttons[] = {BTN_LEFT, BTN_MIDDLE, BTN_RIGHT, BTN_SIDE, BTN_EXTRA};
        int b = int(num(1));
        if (b >= 0 && b < 5) in.button(buttons[b], num(2) != 0);
    } else if (k == "w") in.wheel(num(1), num(2));
    else if (k == "s") in.scroll(num(1), num(2));
    else if (k == "k") {
        int code = int(num(1));
        if (code > 0 && code < KEY_MAX) in.key(code, num(2) != 0);
    } else if (k == "ka") in.releaseAll();
}

void Session::startWebSocket() {
    baseUs_ = nowUs();
    needKey_ = true;
    send({{"t", "stream"}, {"transport", "ws"}, {"baseUs", baseUs_}});
}

void Session::startWebRtc() {
    rtc::Configuration cfg;
    cfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
    cfg.iceServers.emplace_back("stun:stun.cloudflare.com:3478");
    cfg.disableAutoNegotiation = true;
    pc_ = std::make_shared<rtc::PeerConnection>(cfg);
    std::weak_ptr<Session> weak = shared_from_this();

    pc_->onLocalDescription([weak](rtc::Description d) {
        if (auto s = weak.lock()) s->send({{"t", "offer"}, {"sdp", std::string(d)}});
    });
    pc_->onLocalCandidate([weak](rtc::Candidate c) {
        if (auto s = weak.lock()) s->send({{"t", "cand"}, {"cand", std::string(c)}, {"mid", c.mid()}});
    });
    pc_->onStateChange([weak](rtc::PeerConnection::State st) {
        if (auto s = weak.lock()) {
            s->send({{"t", "pc"}, {"state", stateName(st)}});
            if (st == rtc::PeerConnection::State::Connected) s->host_.requestKeyframe();
        }
    });

    baseUs_ = nowUs();
    uint32_t vssrc = 0x6c617300 | (id & 0xff), assrc = 0x6175f000 | (id & 0xff);

    // H.264 in falling order of efficiency: Constrained High, Main (both CABAC), Constrained Baseline.
    rtc::Description::Video vmedia("video", rtc::Description::Direction::SendOnly);
    vmedia.addH264Codec(kPtHigh, "profile-level-id=640c34;packetization-mode=1;level-asymmetry-allowed=1");
    vmedia.addH264Codec(kPtMain, "profile-level-id=4d0034;packetization-mode=1;level-asymmetry-allowed=1");
    vmedia.addH264Codec(kPtBaseline, "profile-level-id=42e034;packetization-mode=1;level-asymmetry-allowed=1");
    vmedia.addSSRC(vssrc, "glass-video", "glass-video", "video");
    vmedia.addExtMap(rtc::Description::Entry::ExtMap(kPlayoutDelayExt, kPlayoutDelayUri));
    video_ = pc_->addTrack(vmedia);
    videoRtp_ = std::make_shared<rtc::RtpPacketizationConfig>(vssrc, "glass-video", kPtHigh, rtc::H264RtpPacketizer::ClockRate);
    // Ask the browser to show each frame as soon as it is decoded.
    videoRtp_->playoutDelayId = kPlayoutDelayExt;
    videoRtp_->playoutDelayMin = 0;
    videoRtp_->playoutDelayMax = 0;
    auto vpack = std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, videoRtp_, 1180);
    vpack->addToChain(std::make_shared<rtc::RtcpSrReporter>(videoRtp_));
    vpack->addToChain(std::make_shared<rtc::RtcpNackResponder>(4096));
    vpack->addToChain(std::make_shared<rtc::PliHandler>([weak] {
        if (auto s = weak.lock()) s->host_.requestKeyframe();
    }));
    video_->setMediaHandler(vpack);

    // Audio in its own stream: browsers delay video to lip-sync streams that share one.
    rtc::Description::Audio amedia("audio", rtc::Description::Direction::SendOnly);
    amedia.addOpusCodec(kPtOpus, "minptime=10;useinbandfec=1;stereo=1;sprop-stereo=1;maxaveragebitrate=510000");
    amedia.addSSRC(assrc, "glass-audio", "glass-audio", "audio");
    audio_ = pc_->addTrack(amedia);
    audioRtp_ = std::make_shared<rtc::RtpPacketizationConfig>(assrc, "glass-audio", kPtOpus, rtc::OpusRtpPacketizer::DefaultClockRate);
    auto apack = std::make_shared<rtc::OpusRtpPacketizer>(audioRtp_);
    apack->addToChain(std::make_shared<rtc::RtcpSrReporter>(audioRtp_));
    audio_->setMediaHandler(apack);

    auto onDc = [weak](rtc::message_variant data) {
        auto s = weak.lock();
        if (!s) return;
        if (auto *text = std::get_if<std::string>(&data)) {
            json e = json::parse(*text, nullptr, false);
            s->onInput(e);
        }
    };
    inputDc_ = pc_->createDataChannel("input");
    inputDc_->onMessage(onDc);
    rtc::DataChannelInit lossy;
    lossy.reliability.unordered = true;
    lossy.reliability.maxRetransmits = 0;
    moveDc_ = pc_->createDataChannel("move", lossy);
    moveDc_->onMessage(onDc);

    send({{"t", "stream"}, {"transport", "webrtc"}, {"baseUs", baseUs_}, {"rtpStart", videoRtp_->startTimestamp}});
    pc_->setLocalDescription(rtc::Description::Type::Offer);
}

void Session::stopMedia() {
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard lk(sendMu_);
        streaming = false;
        pc = std::move(pc_);
        video_.reset();
        audio_.reset();
        inputDc_.reset();
        moveDc_.reset();
    }
    if (pc) pc->close();
}

void Session::wsSend(uint8_t type, bool key, int64_t captureUs, const uint8_t *data, size_t size) {
    rtc::binary msg(10 + size);
    msg[0] = std::byte(type);
    msg[1] = std::byte(key ? 1 : 0);
    std::memcpy(msg.data() + 2, &captureUs, 8);
    std::memcpy(msg.data() + 10, data, size);
    ws_->send(std::move(msg));
}

void Session::sendVideo(const EncodedPacket &p) {
    std::lock_guard lk(sendMu_);
    if (!streaming) return;
    try {
        if (transport_ == "ws") {
            if (!ws_->isOpen()) return;
            // A backed-up socket only adds delay: skip frames until it drains, then restart from a keyframe.
            if (ws_->bufferedAmount() > 512 * 1024) {
                dropped_++;
                if (!needKey_.exchange(true)) host_.requestKeyframe();
                return;
            }
            if (needKey_ && !p.key) {
                dropped_++;
                return;
            }
            needKey_ = false;
            wsSend(1, p.key, p.captureUs, p.data, p.size);
        } else {
            if (!video_ || !video_->isOpen()) return;
            auto *b = reinterpret_cast<const std::byte *>(p.data);
            video_->sendFrame(rtc::binary(b, b + p.size), rtc::FrameInfo(std::chrono::duration<double>((p.captureUs - baseUs_) / 1e6)));
        }
        frames_++;
        videoBytes_ += p.size;
    } catch (const std::exception &e) {
        log("session", "video send: {}", e.what());
    }
}

void Session::sendAudio(const uint8_t *data, size_t size, uint32_t samples, int64_t captureUs) {
    std::lock_guard lk(sendMu_);
    if (!streaming) return;
    try {
        if (transport_ == "ws") {
            if (!ws_->isOpen() || ws_->bufferedAmount() > 512 * 1024) return;
            wsSend(2, false, captureUs, data, size);
        } else {
            if (!audio_ || !audio_->isOpen()) return;
            auto *b = reinterpret_cast<const std::byte *>(data);
            audio_->sendFrame(rtc::binary(b, b + size), rtc::FrameInfo(std::chrono::duration<double>((captureUs - baseUs_) / 1e6)));
        }
        audioBytes_ += size;
    } catch (...) {
    }
}

json Session::stats(double seconds) {
    json j = {
        {"fps", frames_.exchange(0) / seconds},
        {"videoKbps", videoBytes_.exchange(0) * 8 / 1000.0 / seconds},
        {"audioKbps", audioBytes_.exchange(0) * 8 / 1000.0 / seconds},
        {"dropped", dropped_.exchange(0)},
        {"transport", transport_},
    };
    std::lock_guard lk(sendMu_);
    if (pc_) {
        if (auto rtt = pc_->rtt()) j["rtt"] = rtt->count();
        rtc::Candidate local, remote;
        if (pc_->getSelectedCandidatePair(&local, &remote)) {
            j["path"] = {{"local", candidateType(local)}, {"remote", candidateType(remote)},
                         {"remoteAddress", remote.address().value_or("")}, {"localAddress", local.address().value_or("")}};
        }
    }
    return j;
}

Host::Host(std::string key, uint16_t port, std::string bind)
    : key_(std::move(key)), port_(port), bind_(std::move(bind)),
      encoder_([this](const EncodedPacket &p) {
          if (auto s = active_.load()) s->sendVideo(p);
      }),
      startedUs_(nowUs()) {
    staticInfo_ = staticInfo();
    encoders_ = Encoder::available();
    settings_ = {{"output", ""},        {"fps", 60},      {"bitrate", 20000}, {"width", 0},
                 {"encoder", encoders_.empty() ? "nvenc" : encoders_.front()},
                 {"cursor", true},       {"audio", true},  {"audioBitrate", 128}, {"profile", "high"}};
    capture_.onRelease([this] { encoder_.release(); });
}

Host::~Host() {
    running_ = false;
    if (statsThread_.joinable()) statsThread_.join();
    capture_.stop();
    audio_.stop();
    input_.stop();
}

bool Host::checkKey(const std::string &key) {
    std::lock_guard lk(mu_);
    int64_t now = nowUs();
    std::erase_if(failures_, [&](int64_t t) { return now - t > 60'000'000; });
    // Ten wrong keys in a minute locks everyone out for the rest of that minute.
    if (failures_.size() >= 10) return false;
    if (equalConstantTime(key, key_)) return true;
    failures_.push_back(now);
    log("auth", "wrong key ({} in the last minute)", failures_.size());
    return false;
}

json Host::hello() {
    json outputs = json::array();
    for (auto &o : Capture::outputs())
        outputs.push_back({{"name", o.name}, {"description", o.description}, {"width", o.width}, {"height", o.height},
                           {"refresh", o.refreshMhz / 1000.0}});
    std::lock_guard lk(mu_);
    return {{"t", "hello"},
            {"version", kVersion},
            {"info", staticInfo_},
            {"live", liveInfo()},
            {"outputs", outputs},
            {"encoders", encoders_},
            {"audioSink", audio_.sinkName()},
            {"settings", settings_},
            {"serverStarted", startedUs_},
            {"now", nowUs()}};
}

void Host::setProfile(const std::string &profile) {
    std::lock_guard lk(mu_);
    settings_["profile"] = profile;
}

void Host::applySettings(const json &incoming) {
    EncoderConfig ec;
    CaptureConfig cc;
    bool audioOn, captureRunning = capture_.running();
    int audioKbps;
    {
        std::lock_guard lk(mu_);
        for (auto &[k, v] : incoming.items())
            if (settings_.contains(k) && settings_[k].type() == v.type()) settings_[k] = v;
            else if (settings_.contains(k) && settings_[k].is_number() && v.is_number()) settings_[k] = v;
        auto &s = settings_;
        ec.backend = s["encoder"];
        if (std::find(encoders_.begin(), encoders_.end(), ec.backend) == encoders_.end() && !encoders_.empty())
            ec.backend = encoders_.front();
        ec.fps = std::clamp(s["fps"].get<int>(), 10, 240);
        ec.bitrateKbps = std::clamp(s["bitrate"].get<int>(), 500, 200000);
        ec.width = std::max(0, s["width"].get<int>());
        ec.profile = s["profile"];
        cc.output = s["output"];
        cc.paintCursor = s["cursor"];
        cc.maxFps = ec.fps;
        // Scaling happens on the capture GPU, so only native size goes through system RAM.
        cc.sysmem = ec.backend == "nvenc" && ec.width == 0;
        audioOn = s["audio"];
        audioKbps = s["audioBitrate"];
    }
    encoder_.configure(ec);
    audio_.setBitrate(audioKbps);
    if (!captureRunning) return;
    capture_.reconfigure(cc);
    if (audioOn && !audio_.running()) {
        audio_.start([this](const uint8_t *d, size_t n, uint32_t samples, int64_t t) {
            if (auto s = active_.load()) s->sendAudio(d, n, samples, t);
        });
    } else if (!audioOn && audio_.running()) {
        audio_.stop();
    }
}

void Host::startStreaming(const std::shared_ptr<Session> &s, const json &settings) {
    std::shared_ptr<Session> previous;
    {
        std::lock_guard lk(mu_);
        previous = active_.exchange(s);
        s->streaming = true;
    }
    if (previous && previous != s) previous->close("Another device took over");

    applySettings(settings);
    CaptureConfig cc;
    bool audioOn;
    {
        std::lock_guard lk(mu_);
        cc.output = settings_["output"];
        cc.paintCursor = settings_["cursor"];
        cc.maxFps = settings_["fps"];
        cc.sysmem = settings_["encoder"] == "nvenc" && settings_["width"] == 0;
        audioOn = settings_["audio"];
    }
    if (!capture_.running()) {
        input_.start(cc.output);
        capture_.start(cc, [this](const DmabufFrame &f) { encoder_.encode(f); },
                       [this](const DmabufFrame *last) { encoder_.idle(last); });
    }
    if (audioOn && !audio_.running()) {
        audio_.start([this](const uint8_t *d, size_t n, uint32_t samples, int64_t t) {
            if (auto a = active_.load()) a->sendAudio(d, n, samples, t);
        });
    }
    encoder_.requestKeyframe();
    log("host", "streaming to session {}", s->id);
}

void Host::stopStreaming(Session *s) {
    std::shared_ptr<Session> current = active_.load();
    if (!current || current.get() != s) return;
    active_.store(nullptr);
    input_.releaseAll();
    capture_.stop();
    audio_.stop();
    input_.stop();
    log("host", "stopped streaming");
}

void Host::removeSession(Session *s) {
    stopStreaming(s);
    std::lock_guard lk(mu_);
    std::erase_if(sessions_, [&](auto &x) { return x.get() == s; });
}

void Host::statsLoop() {
    int tick = 0;
    while (running_) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        tick++;
        std::vector<std::shared_ptr<Session>> sessions;
        {
            std::lock_guard lk(mu_);
            sessions = sessions_;
        }
        auto active = active_.load();
        json live = tick % 2 == 0 ? liveInfo() : json();
        for (auto &s : sessions) {
            if (!s->authed) continue;
            if (s == active) {
                json j = s->stats(1.0);
                auto es = encoder_.stats();
                j["t"] = "stats";
                j["encoder"] = es.backend;
                j["pipeline"] = es.path;
                j["captureMs"] = es.convertMs;
                j["encodeMs"] = es.encodeMs;
                j["width"] = es.width;
                j["height"] = es.height;
                if (!live.is_null()) j["live"] = live;
                s->send(j);
            } else if (!live.is_null()) {
                s->send({{"t", "live"}, {"live", live}});
            }
        }
    }
}

void Host::run() {
    rtc::InitLogger(rtc::LogLevel::Warning);
    rtc::WebSocketServer::Configuration cfg;
    cfg.port = port_;
    cfg.bindAddress = bind_;
    cfg.maxMessageSize = 1 << 20;
    server_ = std::make_unique<rtc::WebSocketServer>(cfg);
    server_->onClient([this](std::shared_ptr<rtc::WebSocket> ws) {
        std::shared_ptr<Session> s;
        {
            std::lock_guard lk(mu_);
            s = std::make_shared<Session>(*this, ws, nextId_++);
            sessions_.push_back(s);
        }
        s->attach();
        // Unauthenticated sockets get ten seconds.
        std::weak_ptr<Session> weak = s;
        std::thread([weak] {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            if (auto x = weak.lock(); x && !x->authed) x->close("Timed out");
        }).detach();
    });
    log("host", "listening on ws://{}:{}", bind_, port_);
    statsThread_ = std::thread([this] { statsLoop(); });
    while (running_) std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

} // namespace glass
