#pragma once
#include "audio.hpp"
#include "capture.hpp"
#include "encoder.hpp"
#include "input.hpp"

#include <rtc/rtc.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace glass {

using json = nlohmann::json;
class Host;

// One connected page: its WebSocket, and its peer connection once it asks for WebRTC.
class Session : public std::enable_shared_from_this<Session> {
public:
    Session(Host &host, std::shared_ptr<rtc::WebSocket> ws, int id);
    void attach();
    void close(const std::string &reason);
    void send(const json &j);

    void sendVideo(const EncodedPacket &p);
    void sendAudio(const uint8_t *data, size_t size, uint32_t samples, int64_t captureUs);
    json stats(double seconds);

    bool authed = false;
    bool streaming = false;
    const int id;

private:
    void onText(const std::string &text);
    void onBinary(const rtc::binary &data);
    void onInput(const json &msg);
    void startWebRtc();
    void startWebSocket();
    void stopMedia();
    void wsSend(uint8_t type, bool key, int64_t captureUs, const uint8_t *data, size_t size);

    Host &host_;
    std::shared_ptr<rtc::WebSocket> ws_;
    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::Track> video_, audio_;
    std::shared_ptr<rtc::RtpPacketizationConfig> videoRtp_, audioRtp_;
    std::shared_ptr<rtc::DataChannel> inputDc_, moveDc_;
    std::string transport_;
    int64_t baseUs_ = 0;
    std::atomic<bool> needKey_{true};
    std::atomic<uint64_t> videoBytes_{0}, audioBytes_{0}, frames_{0}, dropped_{0};
    std::mutex sendMu_;
};

class Host {
public:
    Host(std::string key, uint16_t port, std::string bind);
    ~Host();
    void run();

    // Called by sessions.
    bool checkKey(const std::string &key);
    json hello();
    void startStreaming(const std::shared_ptr<Session> &s, const json &settings);
    void stopStreaming(Session *s);
    void applySettings(const json &settings);
    void requestKeyframe() { encoder_.requestKeyframe(); }
    void setProfile(const std::string &profile);
    void removeSession(Session *s);
    Input &input() { return input_; }

private:
    void statsLoop();

    std::string key_;
    uint16_t port_;
    std::string bind_;
    std::unique_ptr<rtc::WebSocketServer> server_;
    std::mutex mu_;
    std::vector<std::shared_ptr<Session>> sessions_;
    std::atomic<std::shared_ptr<Session>> active_;
    int nextId_ = 1;

    Capture capture_;
    Encoder encoder_;
    Audio audio_;
    Input input_;
    json settings_;
    json staticInfo_;
    std::vector<std::string> encoders_;
    std::vector<int64_t> failures_;
    std::thread statsThread_;
    std::atomic<bool> running_{true};
    int64_t startedUs_;
};

} // namespace glass
