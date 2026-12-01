#pragma once

#include "auth/xbox_auth.h"
#include "core/types.h"
#include "protocol/gssv_client.h"

#include "vita_h264_assembler.h"
#include "vita_thread.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace xcited::vita {

// Self-contained PS Vita WebRTC + Xbox Remote Play (xHome) streaming engine.
// Built directly on SceNet UDP + OpenSSL DTLS-SRTP + RFC 5389 ICE/STUN + RFC 3711 SRTP + RFC 4960 SCTP/DCEP.
class VitaWebRtcSession {
public:
    using StateCallback = std::function<void(SessionState state, const std::string& message)>;
    using VideoFrameCallback = std::function<void(const uint8_t* annexB, size_t size, bool isKeyframe)>;
    using AudioPacketCallback = std::function<void(const uint8_t* opusData, size_t size)>;
    using GamepadProvider = std::function<GamepadState()>;

    VitaWebRtcSession();
    ~VitaWebRtcSession();

    void setStateCallback(StateCallback cb) { onState_ = std::move(cb); }
    void setVideoFrameCallback(VideoFrameCallback cb) { onVideoFrame_ = std::move(cb); }
    void setAudioPacketCallback(AudioPacketCallback cb) { onAudioPacket_ = std::move(cb); }
    void setGamepadProvider(GamepadProvider cb) { gamepadProvider_ = std::move(cb); }

    bool startRemotePlay(XboxAuth* auth, const std::string& serverId, const AppConfig& config);
    void stop(bool skipRemoteStop = false);

    void requestKeyframe(bool ifr = true);
    void sendGuideButtonPulse();
    void setTargetBitrateKbps(uint32_t kbps);

    SessionState state() const { return state_.load(); }
    std::string statusText() const;
    StreamStats getStats() const;

    struct LiveDiagnostics {
        RtpMetrics rtp{};
        double bitrateMbps = 0.0;
        double loss1sPct = 0.0;
        double maxUdpGapMs = 0.0;
        uint32_t maxUdpBurst = 0;
        uint32_t targetKbps = 0;
        uint32_t rembMbps = 0;
        uint64_t nacksSent = 0;
        uint64_t idrRequests = 0;
        std::string iceType;
    };
    LiveDiagnostics getDiagnostics(bool resetPeaks = false);

private:
    void setState(SessionState st, const std::string& msg);
    void runSession(XboxAuth* auth, std::string serverId, AppConfig config);

    StateCallback onState_;
    VideoFrameCallback onVideoFrame_;
    AudioPacketCallback onAudioPacket_;
    GamepadProvider gamepadProvider_;

    GssvClient gssv_;
    SessionHandle sessionHandle_{};
    VitaH264Assembler h264_;

    std::atomic<SessionState> state_{SessionState::Disconnected};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> keyframeRequested_{false};
    std::atomic<bool> guidePulsePending_{false};
    std::atomic<uint32_t> targetBitrateKbps_{6000};

    mutable std::mutex statusMutex_;
    std::string statusText_ = "Idle";

    mutable std::mutex statsMutex_;
    StreamStats stats_{};
    std::atomic<double> loss1sPct_{0.0};
    std::atomic<double> maxUdpGapMs_{0.0};
    std::atomic<uint32_t> maxUdpBurst_{0};

    VitaThread workerThread_;
};

} // namespace xcited::vita
