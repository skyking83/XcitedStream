#pragma once

#include "core/types.h"
#include "auth/xbox_auth.h"
#include "protocol/gssv_client.h"
#include "webrtc/h264_depacketizer.h"

#include <memory>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>
#include <vector>

namespace rtc {
class PeerConnection;
class DataChannel;
class Track;
}

namespace xcited {

class XboxRtcpSession;

class StreamSession {
public:
    using VideoFrameCallback = std::function<void(AssembledVideoFrame&&)>;
    using AudioPacketCallback = std::function<void(const uint8_t* opusData, size_t size, uint32_t rtpTimestamp)>;
    using RumbleCallback = std::function<void(const RumbleCommand&)>;
    using StateCallback = std::function<void(SessionState state, const std::string& statusText)>;
    using GamepadPollCallback = std::function<std::vector<GamepadState>()>;

    StreamSession();
    ~StreamSession();

    void setVideoFrameCallback(VideoFrameCallback cb) { onVideoFrame_ = std::move(cb); }
    void setAudioPacketCallback(AudioPacketCallback cb) { onAudioPacket_ = std::move(cb); }
    void setRumbleCallback(RumbleCallback cb) { onRumble_ = std::move(cb); }
    void setStateCallback(StateCallback cb) { onState_ = std::move(cb); }
    void setGamepadPollCallback(GamepadPollCallback cb) { onGamepadPoll_ = std::move(cb); }

    bool connectAsync(StreamMode mode,
                      XboxAuth& auth,
                      const std::string& targetId,
                      const AppConfig& config);

    void disconnect();

    SessionState state() const { return state_.load(); }
    std::string statusText() const;
    StreamStats getNetworkStats() const;

    void requestKeyframe(bool ifr = true);
    void sendGuideButtonPulse();
    void queueMouseEvent(const MouseInputEvent& ev);
    void queueKeyboardEvent(const KeyboardInputEvent& ev);
    void queueVideoFrameMetadata(const VideoFrameMetadata& meta);

    // Push Opus-encoded mic frame (24kHz/48kHz mono) to WebRTC audio uplink
    void pushMicrophoneOpusFrame(const uint8_t* opusData, size_t size, uint32_t rtpTimestampDelta);
    void updateVideoSettings(const VideoSettings& video);

private:
    void runConnectSequence(StreamMode mode, XboxAuth* auth, std::string targetId, AppConfig config);
    void setupPeerConnection(const AppConfig& config);
    void setupDataChannels(const AppConfig& config);
    void sendMessageChannelHandshake();
    void sendMessageChannelConfig(const AppConfig& config);
    void handleMessageChannelText(const std::string& text);
    void sendControlAuthorization();
    void sendGamepadChanged(uint8_t index, bool added);
    void inputLoopThread(uint32_t pollingRateHz);
    void keepaliveLoopThread();
    void setState(SessionState s, const std::string& msg);

    VideoFrameCallback onVideoFrame_;
    AudioPacketCallback onAudioPacket_;
    RumbleCallback onRumble_;
    StateCallback onState_;
    GamepadPollCallback onGamepadPoll_;

    GssvClient gssv_;
    SessionHandle sessionHandle_;
    AppConfig activeConfig_;
    H264RtpDepacketizer h264Depacketizer_;

    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::Track> videoTrack_;
    std::shared_ptr<rtc::Track> audioTrack_;
    std::shared_ptr<XboxRtcpSession> rtcpSession_;
    std::shared_ptr<rtc::DataChannel> controlDc_;
    std::shared_ptr<rtc::DataChannel> messageDc_;
    std::shared_ptr<rtc::DataChannel> inputDc_;
    std::shared_ptr<rtc::DataChannel> chatDc_;

    std::atomic<SessionState> state_{SessionState::Disconnected};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> handshakeDone_{false};
    mutable std::mutex statusMutex_;
    std::string statusText_ = "Disconnected";

    std::mutex iceMutex_;
    std::vector<RemoteIceCandidate> localIceCandidates_;
    std::atomic<bool> iceGatheringComplete_{false};

    std::mutex inputQueueMutex_;
    std::vector<MouseInputEvent> mouseQueue_;
    std::vector<KeyboardInputEvent> keyboardQueue_;
    std::vector<VideoFrameMetadata> metadataQueue_;
    std::atomic<bool> guidePulsePending_{false};
    std::atomic<bool> keyframeReqPending_{false};
    uint32_t inputSeq_ = 0;
    std::array<bool, 4> gamepadAnnounced_{false, false, false, false};

    uint16_t micRtpSeq_ = 1;
    uint32_t micRtpTs_ = 0;

    std::thread connectThread_;
    std::thread inputThread_;
    std::thread keepaliveThread_;

    mutable std::mutex statsMutex_;
    double lastBitrateMbps_ = 0.0;
    uint64_t lastBitrateBytes_ = 0;
    double lastBitrateTimeMs_ = 0.0;
    std::string activeCandidateType_;
    double lastRttMs_ = 0.0;
    uint64_t keyframeReqCount_ = 0;
};

} // namespace xcited
