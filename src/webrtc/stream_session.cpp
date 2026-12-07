#include "webrtc/stream_session.h"
#include "webrtc/xbox_rtcp_session.h"
#include "protocol/sdp_utils.h"
#include "protocol/input_packet.h"
#include "core/logger.h"

#include <rtc/rtc.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <random>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace xcited {

namespace {

constexpr const char* kXboxControlAccessKey = "4BDB3609-C1F1-4195-9B37-FEFF45DA8B8E";
constexpr uint32_t kMicRtpSsrc = 0x58434954u; // "XCIT"

double steadyNowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string generateUuidV4() {
    thread_local std::mt19937_64 rng([]() {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    }());
    std::uniform_int_distribution<uint64_t> dist;
    uint64_t a = dist(rng);
    uint64_t b = dist(rng);

    // RFC 4122 version 4 & variant 1
    a = (a & 0xFFFFFFFFFFFF0FFFull) | 0x0000000000004000ull;
    b = (b & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull;

    std::ostringstream oss;
    oss << std::hex << std::setfill('0')
        << std::setw(8) << static_cast<uint32_t>(a >> 32) << '-'
        << std::setw(4) << static_cast<uint16_t>((a >> 16) & 0xFFFF) << '-'
        << std::setw(4) << static_cast<uint16_t>(a & 0xFFFF) << '-'
        << std::setw(4) << static_cast<uint16_t>(b >> 48) << '-'
        << std::setw(12) << (b & 0x0000FFFFFFFFFFFFull);
    return oss.str();
}

std::pair<int, int> resolutionDimensions(ResolutionTier tier) {
    switch (tier) {
    case ResolutionTier::Res720p:
        return {1280, 720};
    case ResolutionTier::Res1080p:
    case ResolutionTier::Res1080pHQ:
        return {1920, 1080};
    case ResolutionTier::Res1440p:
    default:
        return {2560, 1440};
    }
}

std::string candidateTypeToString(rtc::Candidate::Type type) {
    switch (type) {
    case rtc::Candidate::Type::Host:
        return "host";
    case rtc::Candidate::Type::ServerReflexive:
        return "srflx";
    case rtc::Candidate::Type::PeerReflexive:
        return "prflx";
    case rtc::Candidate::Type::Relayed:
        return "relay";
    default:
        return "";
    }
}

void initRtcLoggerOnce() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        rtc::InitLogger(rtc::LogLevel::Warning, [](rtc::LogLevel level, std::string message) {
            switch (level) {
            case rtc::LogLevel::Fatal:
            case rtc::LogLevel::Error:
                LOG_ERROR("libdatachannel", message);
                break;
            case rtc::LogLevel::Warning:
                LOG_WARN("libdatachannel", message);
                break;
            default:
                LOG_DEBUG("libdatachannel", message);
                break;
            }
        });
    });
}

} // namespace

StreamSession::StreamSession() {
    initRtcLoggerOnce();

    h264Depacketizer_.setFrameCallback([this](AssembledVideoFrame&& frame) {
        if (!stopRequested_.load() && onVideoFrame_) {
            onVideoFrame_(std::move(frame));
        }
    });

    h264Depacketizer_.setKeyframeRequestCallback([this]() {
        if (!stopRequested_.load()) {
            // Defer keyframe request to inputLoopThread so we never re-enter libdatachannel SCTP from onMessage
            keyframeReqPending_.store(true);
        }
    });
}

StreamSession::~StreamSession() {
    disconnect();
}

bool StreamSession::connectAsync(StreamMode mode,
                                 XboxAuth& auth,
                                 const std::string& targetId,
                                 const AppConfig& config) {
    disconnect();

    stopRequested_.store(false);
    handshakeDone_.store(false);
    iceGatheringComplete_.store(false);
    guidePulsePending_.store(false);
    keyframeReqPending_.store(false);
    activeConfig_ = config;
    inputSeq_ = 0;
    gamepadAnnounced_.fill(false);
    micRtpSeq_ = 1;
    micRtpTs_ = 0;

    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        lastBitrateMbps_ = 0.0;
        lastBitrateBytes_ = 0;
        lastBitrateTimeMs_ = steadyNowMs();
        activeCandidateType_.clear();
        lastRttMs_ = 0.0;
        keyframeReqCount_ = 0;
    }

    setState(SessionState::Authenticating, "Starting streaming session...");
    connectThread_ = std::thread(&StreamSession::runConnectSequence, this, mode, &auth, targetId, config);
    return true;
}

void StreamSession::disconnect() {
    stopRequested_.store(true);

    const auto selfId = std::this_thread::get_id();
    if (connectThread_.joinable() && connectThread_.get_id() != selfId) {
        connectThread_.join();
    }

    // Detach callbacks first so no new WebRTC callbacks can spawn worker threads during teardown
    auto safeResetCallbacks = [](const auto& obj) {
        if (!obj) return;
        try {
            obj->resetCallbacks();
        } catch (...) {
        }
    };
    safeResetCallbacks(controlDc_);
    safeResetCallbacks(messageDc_);
    safeResetCallbacks(inputDc_);
    safeResetCallbacks(chatDc_);
    safeResetCallbacks(videoTrack_);
    safeResetCallbacks(audioTrack_);
    safeResetCallbacks(pc_);

    // Close PeerConnection & data channels BEFORE joining worker threads so any blocked send unblocks immediately
    auto safeClose = [](const auto& obj) {
        if (!obj) return;
        try {
            obj->close();
        } catch (...) {
        }
    };
    safeClose(controlDc_);
    safeClose(messageDc_);
    safeClose(inputDc_);
    safeClose(chatDc_);
    safeClose(videoTrack_);
    safeClose(audioTrack_);
    safeClose(pc_);

    // Join worker threads while shared_ptr members are still alive
    if (inputThread_.joinable() && inputThread_.get_id() != selfId) {
        inputThread_.join();
    }
    if (keepaliveThread_.joinable() && keepaliveThread_.get_id() != selfId) {
        keepaliveThread_.join();
    }

    // Release WebRTC channels and peer connection
    auto controlDc = std::move(controlDc_);
    auto messageDc = std::move(messageDc_);
    auto inputDc = std::move(inputDc_);
    auto chatDc = std::move(chatDc_);
    auto videoTrack = std::move(videoTrack_);
    auto audioTrack = std::move(audioTrack_);
    auto pc = std::move(pc_);
    rtcpSession_.reset();

    // Notify Xbox GSSV backend to release the session
    if (!sessionHandle_.sessionPath.empty() && !sessionHandle_.token.empty()) {
        gssv_.stopSession(sessionHandle_, activeConfig_.video);
    }
    sessionHandle_ = SessionHandle{};

    {
        std::lock_guard<std::mutex> lock(iceMutex_);
        localIceCandidates_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(inputQueueMutex_);
        mouseQueue_.clear();
        keyboardQueue_.clear();
        metadataQueue_.clear();
    }

    h264Depacketizer_.reset();
    handshakeDone_.store(false);
    iceGatheringComplete_.store(false);
    gamepadAnnounced_.fill(false);

    if (state_.load() != SessionState::Disconnected) {
        setState(SessionState::Disconnected, "Disconnected");
    }
}

std::string StreamSession::statusText() const {
    std::lock_guard<std::mutex> lock(statusMutex_);
    return statusText_;
}

StreamStats StreamSession::getNetworkStats() const {
    StreamStats stats{};
    const RtpMetrics rtp = h264Depacketizer_.getMetrics();

    stats.jitterMs = rtp.jitterMs;
    stats.framesDropped = rtp.framesDropped;
    const uint64_t totalPackets = rtp.packetsReceived + rtp.packetsLost;
    if (totalPackets > 0) {
        stats.packetLossPct = 100.0 * static_cast<double>(rtp.packetsLost) / static_cast<double>(totalPackets);
    }
    stats.codecName = "H.264";

    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        stats.bitrateMbps = lastBitrateMbps_;
        stats.rttMs = lastRttMs_;
        stats.iceCandidateType = activeCandidateType_;
        stats.keyframeRequests = keyframeReqCount_;
    }

    if (auto rtcp = rtcpSession_) {
        const auto m = rtcp->getMetrics();
        stats.nacksSent = m.nacksSent;
        stats.packetsRecovered = m.packetsRecovered;
        stats.rembMbps = m.targetBitrateBps / 1'000'000u;
    }
    if (auto inDc = inputDc_) {
        stats.unorderedInputActive = inDc->reliability().unordered;
    }

    return stats;
}

void StreamSession::requestKeyframe(bool ifr) {
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        keyframeReqCount_++;
    }

    auto dc = controlDc_;
    if (dc && dc->isOpen() && dc->bufferedAmount() < 32768) {
        nlohmann::json msg = {
            {"message", "videoKeyframeRequested"},
            {"ifrRequested", ifr},
        };
        try {
            dc->send(msg.dump());
        } catch (const std::exception& e) {
            LOG_WARN("WebRTC", std::string("Failed to send keyframe request on control DC: ") + e.what());
        }
    }

    auto vt = videoTrack_;
    if (vt && vt->isOpen()) {
        try {
            vt->requestKeyframe();
        } catch (...) {
        }
    }
}

void StreamSession::sendGuideButtonPulse() {
    guidePulsePending_.store(true);
}

void StreamSession::queueMouseEvent(const MouseInputEvent& ev) {
    std::lock_guard<std::mutex> lock(inputQueueMutex_);
    if (mouseQueue_.size() < 64) {
        mouseQueue_.push_back(ev);
    }
}

void StreamSession::queueKeyboardEvent(const KeyboardInputEvent& ev) {
    std::lock_guard<std::mutex> lock(inputQueueMutex_);
    if (keyboardQueue_.size() < 64) {
        keyboardQueue_.push_back(ev);
    }
}

void StreamSession::queueVideoFrameMetadata(const VideoFrameMetadata& meta) {
    std::lock_guard<std::mutex> lock(inputQueueMutex_);
    if (metadataQueue_.size() >= 32) {
        metadataQueue_.erase(metadataQueue_.begin());
    }
    metadataQueue_.push_back(meta);
}

void StreamSession::pushMicrophoneOpusFrame(const uint8_t* opusData, size_t size, uint32_t rtpTimestampDelta) {
    if (!opusData || size == 0 || stopRequested_.load()) {
        return;
    }

    auto track = audioTrack_;
    if (!track || !track->isOpen()) {
        return;
    }

    const uint16_t seq = micRtpSeq_++;
    micRtpTs_ += rtpTimestampDelta;
    const uint32_t ts = micRtpTs_;

    std::vector<uint8_t> rtp(12 + size);
    rtp[0] = 0x80; // V=2, P=0, X=0, CC=0
    rtp[1] = 111;  // M=0, PT=111 (Opus)
    rtp[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
    rtp[3] = static_cast<uint8_t>(seq & 0xFF);
    rtp[4] = static_cast<uint8_t>((ts >> 24) & 0xFF);
    rtp[5] = static_cast<uint8_t>((ts >> 16) & 0xFF);
    rtp[6] = static_cast<uint8_t>((ts >> 8) & 0xFF);
    rtp[7] = static_cast<uint8_t>(ts & 0xFF);
    rtp[8] = static_cast<uint8_t>((kMicRtpSsrc >> 24) & 0xFF);
    rtp[9] = static_cast<uint8_t>((kMicRtpSsrc >> 16) & 0xFF);
    rtp[10] = static_cast<uint8_t>((kMicRtpSsrc >> 8) & 0xFF);
    rtp[11] = static_cast<uint8_t>(kMicRtpSsrc & 0xFF);
    std::memcpy(rtp.data() + 12, opusData, size);

    try {
        track->send(reinterpret_cast<const std::byte*>(rtp.data()), rtp.size());
    } catch (const std::exception& e) {
        LOG_DEBUG("WebRTC", std::string("Mic Opus RTP send error: ") + e.what());
    }
}

void StreamSession::updateVideoSettings(const VideoSettings& video) {
    const bool resolutionChanged = (activeConfig_.video.resolution != video.resolution);
    const bool bitrateChanged = (activeConfig_.video.maxBitrateKbps != video.maxBitrateKbps);
    activeConfig_.video = video;
    h264Depacketizer_.setLowLatencyMode(video.forceLowLatencyJitter, video.jitterBufferMaxFrames);

    if (auto rtcp = rtcpSession_) {
        rtcp->setNackEnabled(video.enableRtcpNack);
        rtcp->setTargetBitrateBps(video.maxBitrateKbps * 1000u);
    }
    if (bitrateChanged) {
        if (auto vt = videoTrack_; vt && vt->isOpen()) {
            try {
                vt->requestBitrate(video.maxBitrateKbps * 1000u);
                LOG_INFO("WebRTC", "Updated RTCP REMB target bitrate to " +
                                       std::to_string(video.maxBitrateKbps / 1000u) + " Mbps");
            } catch (...) {
            }
        }
    }

    if (resolutionChanged && handshakeDone_.load()) {
        auto dc = messageDc_;
        if (dc && dc->isOpen()) {
            const auto [width, height] = resolutionDimensions(video.resolution);
            nlohmann::json dimsContent = {
                {"horizontal", width},
                {"vertical", height},
                {"preferredWidth", width},
                {"preferredHeight", height},
                {"safeAreaLeft", 0},
                {"safeAreaTop", 0},
                {"safeAreaRight", width},
                {"safeAreaBottom", height},
                {"supportsCustomResolution", true},
            };
            nlohmann::json dimsMsg = {
                {"type", "Message"},
                {"id", generateUuidV4()},
                {"target", "/streaming/characteristics/dimensionschanged"},
                {"content", dimsContent.dump()},
            };
            try {
                dc->send(dimsMsg.dump());
            } catch (...) {
            }
            requestKeyframe(true);
        }
    }
}

void StreamSession::runConnectSequence(StreamMode mode, XboxAuth* auth, std::string targetId, AppConfig config) {
    if (!auth) {
        setState(SessionState::Error, "Authentication provider unavailable");
        return;
    }

    auto sleepInterruptible = [this](int totalMs) -> bool {
        int remaining = totalMs;
        while (remaining > 0) {
            if (stopRequested_.load()) {
                return false;
            }
            const int chunk = std::min(remaining, 50);
            std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
            remaining -= chunk;
        }
        return !stopRequested_.load();
    };

    try {
        // Step 1: Ensure a valid streaming token (xHome or xCloud), refreshing if needed
        setState(SessionState::Authenticating, "Validating Xbox streaming token...");
        StreamingToken token = (mode == StreamMode::RemotePlay)
                                   ? auth->state().xHomeToken
                                   : auth->state().xCloudToken;
        std::string err;
        if (!token.valid()) {
            LOG_INFO("Session", "Streaming token expired or missing, refreshing...");
            if (!auth->refreshStreamingTokens(err)) {
                if (!stopRequested_.load()) {
                    setState(SessionState::Error, "Token refresh failed: " + err);
                }
                return;
            }
            token = (mode == StreamMode::RemotePlay)
                        ? auth->state().xHomeToken
                        : auth->state().xCloudToken;
            if (!token.valid()) {
                if (!stopRequested_.load()) {
                    setState(SessionState::Error,
                             mode == StreamMode::RemotePlay
                                 ? "No valid Xbox Remote Play (xHome) token available."
                                 : "No valid Xbox Cloud Gaming (xCloud) token available.");
                }
                return;
            }
        }
        if (stopRequested_.load()) return;

        // Step 2: Start GSSV session
        setState(SessionState::Provisioning,
                 mode == StreamMode::RemotePlay
                     ? "Starting Xbox Remote Play session..."
                     : "Starting Xbox Cloud Gaming session...");
        if (!gssv_.startSession(mode, token, targetId, config, sessionHandle_, err)) {
            if (!stopRequested_.load()) {
                setState(SessionState::Error, "Failed to start session: " + err);
            }
            return;
        }
        if (stopRequested_.load()) return;

        // Step 3: Poll GSSV session state every 500ms until Provisioned (handling xHome MSAL ReadyToConnect)
        bool msalSent = false;
        bool provisioned = false;
        constexpr int kMaxPollAttempts = 240; // ~2 minutes
        for (int attempt = 0; attempt < kMaxPollAttempts && !stopRequested_.load(); ++attempt) {
            std::string sessionState;
            err.clear();
            if (!gssv_.pollSessionState(sessionHandle_, config.video, sessionState, err)) {
                if (!stopRequested_.load()) {
                    setState(SessionState::Error, "Session state poll failed: " + err);
                }
                return;
            }

            LOG_DEBUG("Session", "GSSV session state: " + sessionState);

            if (sessionState == "Provisioned") {
                provisioned = true;
                break;
            } else if (sessionState == "ReadyToConnect") {
                if (!msalSent) {
                    setState(SessionState::WaitingForConsoleAuth, "Authorizing console connection (MSAL)...");
                    std::string msalLpt;
                    if (!auth->acquireMsalTransferToken(msalLpt, err)) {
                        if (!stopRequested_.load()) {
                            setState(SessionState::Error, "MSAL transfer token failed: " + err);
                        }
                        return;
                    }
                    if (!gssv_.sendMsalConnect(sessionHandle_, config.video, msalLpt, err)) {
                        if (!stopRequested_.load()) {
                            setState(SessionState::Error, "MSAL console connect failed: " + err);
                        }
                        return;
                    }
                    msalSent = true;
                    setState(SessionState::Provisioning, "Console authorized, waiting for stream ready...");
                }
            } else if (sessionState == "Failed" || sessionState == "Error") {
                if (!stopRequested_.load()) {
                    std::string msg = err.empty()
                                          ? "Xbox session failed during provisioning."
                                          : ("Session failed: " + err);
                    if (err.find("ErrorCallingWNS") != std::string::npos ||
                        err.find("WaitingForServerToRegister") != std::string::npos) {
                        msg += " — Restart your Xbox console or toggle Settings -> Remote features off & on.";
                    }
                    setState(SessionState::Error, msg);
                }
                return;
            } else {
                setState(SessionState::Provisioning, "Provisioning Xbox stream (" + sessionState + ")...");
            }

            if (!sleepInterruptible(500)) {
                return;
            }
        }

        if (stopRequested_.load()) return;
        if (!provisioned) {
            setState(SessionState::Error, "Timed out waiting for Xbox session to provision.");
            return;
        }

        // Step 4: Setup PeerConnection, media tracks, data channels, and exchange SDP
        setState(SessionState::NegotiatingWebRTC, "Negotiating WebRTC SDP...");
        h264Depacketizer_.reset();
        h264Depacketizer_.setLowLatencyMode(config.video.forceLowLatencyJitter, config.video.jitterBufferMaxFrames);

        {
            std::lock_guard<std::mutex> lock(iceMutex_);
            localIceCandidates_.clear();
        }
        iceGatheringComplete_.store(false);

        setupPeerConnection(config);
        setupDataChannels(config);

        pc_->setLocalDescription(rtc::Description::Type::Offer);
        auto localDescOpt = pc_->localDescription();
        if (!localDescOpt.has_value()) {
            setState(SessionState::Error, "Failed to generate local WebRTC SDP offer.");
            return;
        }

        const std::string rawOfferSdp = localDescOpt->generateSdp();
        const std::string tunedOfferSdp = SdpUtils::tuneLocalOfferSdp(rawOfferSdp, config.video, config.audio);

        std::string answerSdp;
        if (!gssv_.exchangeSdp(sessionHandle_, config.video, tunedOfferSdp, answerSdp, err)) {
            if (!stopRequested_.load()) {
                setState(SessionState::Error, "SDP exchange failed: " + err);
            }
            return;
        }
        if (stopRequested_.load()) return;

        pc_->setRemoteDescription(rtc::Description(answerSdp, rtc::Description::Type::Answer));

        // Step 5: Wait up to 3 seconds for local ICE candidates, then exchange & apply remote candidates
        setState(SessionState::ConnectingICE, "Gathering & exchanging ICE candidates...");
        const double gatherStartMs = steadyNowMs();
        constexpr double kMaxIceGatherWaitMs = 3000.0;
        constexpr double kMinGatherWithCandidatesMs = 400.0;

        while (!stopRequested_.load()) {
            if (iceGatheringComplete_.load()) {
                break;
            }
            const double elapsedMs = steadyNowMs() - gatherStartMs;
            if (elapsedMs >= kMaxIceGatherWaitMs) {
                break;
            }
            bool hasCandidates = false;
            {
                std::lock_guard<std::mutex> lock(iceMutex_);
                hasCandidates = !localIceCandidates_.empty();
            }
            if (hasCandidates && elapsedMs >= 1500.0 && elapsedMs >= kMinGatherWithCandidatesMs) {
                break;
            }
            if (!sleepInterruptible(50)) {
                return;
            }
        }
        if (stopRequested_.load()) return;

        std::vector<RemoteIceCandidate> localCandidates;
        {
            std::lock_guard<std::mutex> lock(iceMutex_);
            localCandidates = localIceCandidates_;
        }

        LOG_INFO("WebRTC", "Exchanging " + std::to_string(localCandidates.size()) + " local ICE candidates...");
        std::vector<RemoteIceCandidate> rawRemoteCandidates;
        if (!gssv_.exchangeIce(sessionHandle_, config.video, localCandidates, rawRemoteCandidates, err)) {
            if (!stopRequested_.load() && !handshakeDone_.load() && state_.load() != SessionState::Streaming) {
                setState(SessionState::Error, "ICE exchange failed: " + err);
            }
            return;
        }
        if (stopRequested_.load()) return;

        // On fast LAN links, ICE + DTLS + Xbox HandshakeAck can complete using SDP-embedded candidates
        // before GSSV's HTTP ICE exchange returns. Never regress an already-streaming session back to ConnectingICE.
        if (handshakeDone_.load() || state_.load() == SessionState::Streaming) {
            LOG_INFO("WebRTC", "Stream already established before ICE HTTP response; skipping late remote candidates.");
            return;
        }

        const std::vector<RemoteIceCandidate> expandedRemote = SdpUtils::expandRemoteCandidates(rawRemoteCandidates);
        LOG_INFO("WebRTC", "Adding " + std::to_string(expandedRemote.size()) + " remote ICE candidates (from " +
                               std::to_string(rawRemoteCandidates.size()) + " raw)");

        for (const auto& cand : expandedRemote) {
            if (stopRequested_.load() || handshakeDone_.load() || state_.load() == SessionState::Streaming) return;
            if (cand.candidate.empty()) continue;
            try {
                pc_->addRemoteCandidate(rtc::Candidate(cand.candidate, cand.sdpMid));
            } catch (const std::exception& e) {
                LOG_WARN("WebRTC", std::string("Ignored remote ICE candidate: ") + e.what());
            }
        }

        if (!stopRequested_.load() && !handshakeDone_.load() && state_.load() != SessionState::Streaming) {
            setState(SessionState::ConnectingICE, "Establishing DTLS/SRTP media link...");
        }
    } catch (const std::exception& e) {
        if (!stopRequested_.load()) {
            setState(SessionState::Error, std::string("Connection error: ") + e.what());
        }
    }
}

void StreamSession::setupPeerConnection(const AppConfig& config) {
    rtc::Configuration rtcCfg;
    rtcCfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
    rtcCfg.iceServers.emplace_back("stun:stun1.l.google.com:19302");
    rtcCfg.disableAutoNegotiation = true;

    pc_ = std::make_shared<rtc::PeerConnection>(rtcCfg);

    pc_->onStateChange([this](rtc::PeerConnection::State state) {
        if (stopRequested_.load()) return;

        switch (state) {
        case rtc::PeerConnection::State::Connecting:
            LOG_INFO("WebRTC", "PeerConnection state: Connecting");
            break;
        case rtc::PeerConnection::State::Connected: {
            LOG_INFO("WebRTC", "PeerConnection state: Connected");
            auto pc = pc_;
            if (pc) {
                try {
                    rtc::Candidate localCand;
                    rtc::Candidate remoteCand;
                    if (pc->getSelectedCandidatePair(&localCand, &remoteCand)) {
                        std::lock_guard<std::mutex> lock(statsMutex_);
                        activeCandidateType_ = candidateTypeToString(localCand.type());
                    }
                    if (auto rtt = pc->rtt(); rtt.has_value()) {
                        std::lock_guard<std::mutex> lock(statsMutex_);
                        lastRttMs_ = static_cast<double>(rtt->count());
                    }
                } catch (...) {
                }
            }
            break;
        }
        case rtc::PeerConnection::State::Disconnected:
            LOG_WARN("WebRTC", "PeerConnection state: Disconnected");
            if (state_.load() == SessionState::Streaming) {
                setState(SessionState::Disconnected, "WebRTC connection lost");
            }
            break;
        case rtc::PeerConnection::State::Failed:
            LOG_ERROR("WebRTC", "PeerConnection state: Failed");
            setState(SessionState::Error, "WebRTC ICE/DTLS connection failed");
            break;
        case rtc::PeerConnection::State::Closed:
            LOG_INFO("WebRTC", "PeerConnection state: Closed");
            break;
        default:
            break;
        }
    });

    pc_->onGatheringStateChange([this](rtc::PeerConnection::GatheringState state) {
        if (stopRequested_.load()) return;
        if (state == rtc::PeerConnection::GatheringState::Complete) {
            LOG_DEBUG("WebRTC", "ICE gathering complete");
            iceGatheringComplete_.store(true);
        }
    });

    pc_->onLocalCandidate([this](rtc::Candidate cand) {
        if (stopRequested_.load()) return;
        RemoteIceCandidate entry;
        entry.candidate = cand.candidate();
        entry.sdpMid = cand.mid();
        entry.sdpMLineIndex = 0;

        std::lock_guard<std::mutex> lock(iceMutex_);
        localIceCandidates_.push_back(std::move(entry));
    });

    // Video track: RecvOnly H.264 (mid "0" matching browser/Xbox WebRTC m-line ordering)
    rtc::Description::Video videoDesc("0", rtc::Description::Direction::RecvOnly);
    videoDesc.addH264Codec(96, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032");
    videoDesc.addH264Codec(98, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4d0032");
    videoDesc.addH264Codec(100, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e032");
    videoTrack_ = pc_->addTrack(videoDesc);

    // Attach custom RTCP session (accurate RR + high-bitrate REMB + RFC 4585 NACK + PLI)
    const uint32_t targetBitrateBps = std::max<uint32_t>(config.video.maxBitrateKbps, 5000u) * 1000u;
    rtcpSession_ = std::make_shared<XboxRtcpSession>(targetBitrateBps, config.video.enableRtcpNack);
    videoTrack_->setMediaHandler(rtcpSession_);
    LOG_INFO("WebRTC", "Attached XboxRtcpSession (REMB=" +
                           std::to_string(targetBitrateBps / 1'000'000u) + " Mbps, NACK=" +
                           (config.video.enableRtcpNack ? "on" : "off") + ")");

    videoTrack_->onMessage([this](rtc::message_variant data) {
        if (stopRequested_.load()) return;
        if (!std::holds_alternative<rtc::binary>(data)) return;

        const auto& bin = std::get<rtc::binary>(data);
        if (bin.empty()) return;

        h264Depacketizer_.pushRtpPacket(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());

        // Periodically compute moving video bitrate (every ~500 ms)
        const double now = steadyNowMs();
        std::lock_guard<std::mutex> lock(statsMutex_);
        if (lastBitrateTimeMs_ <= 0.0) {
            lastBitrateTimeMs_ = now;
            lastBitrateBytes_ = h264Depacketizer_.getMetrics().bytesReceived;
        } else if (now - lastBitrateTimeMs_ >= 500.0) {
            const uint64_t totalBytes = h264Depacketizer_.getMetrics().bytesReceived;
            const double deltaSec = (now - lastBitrateTimeMs_) / 1000.0;
            const uint64_t deltaBytes = (totalBytes >= lastBitrateBytes_) ? (totalBytes - lastBitrateBytes_) : 0;
            const double instantMbps = (static_cast<double>(deltaBytes) * 8.0) / (deltaSec * 1'000'000.0);
            lastBitrateMbps_ = (lastBitrateMbps_ > 0.0) ? (0.7 * lastBitrateMbps_ + 0.3 * instantMbps) : instantMbps;
            lastBitrateBytes_ = totalBytes;
            lastBitrateTimeMs_ = now;
        }
    });

    // Audio track: SendRecv Opus stereo (mid "1" matching browser/Xbox WebRTC m-line ordering)
    rtc::Description::Audio audioDesc("1", rtc::Description::Direction::SendRecv);
    audioDesc.addOpusCodec(111, "minptime=10;useinbandfec=1;stereo=1");
    audioDesc.addSSRC(kMicRtpSsrc, "xcited-mic");
    audioTrack_ = pc_->addTrack(audioDesc);

    audioTrack_->onMessage([this](rtc::message_variant data) {
        if (stopRequested_.load()) return;
        if (!std::holds_alternative<rtc::binary>(data)) return;

        const auto& bin = std::get<rtc::binary>(data);
        const size_t size = bin.size();
        if (size < 12) return;

        const auto* raw = reinterpret_cast<const uint8_t*>(bin.data());
        const uint8_t version = (raw[0] >> 6) & 0x03;
        if (version != 2) return;

        // Ignore muxed RTCP packets
        if (raw[1] >= 200 && raw[1] <= 207) return;

        const bool hasPadding = (raw[0] & 0x20) != 0;
        const bool hasExtension = (raw[0] & 0x10) != 0;
        const uint8_t csrcCount = raw[0] & 0x0F;

        const uint32_t rtpTs =
            (static_cast<uint32_t>(raw[4]) << 24) |
            (static_cast<uint32_t>(raw[5]) << 16) |
            (static_cast<uint32_t>(raw[6]) << 8) |
            static_cast<uint32_t>(raw[7]);

        size_t offset = 12 + static_cast<size_t>(csrcCount) * 4;
        if (offset > size) return;

        if (hasExtension) {
            if (offset + 4 > size) return;
            const uint16_t extWords =
                static_cast<uint16_t>((static_cast<uint16_t>(raw[offset + 2]) << 8) | raw[offset + 3]);
            offset += 4 + static_cast<size_t>(extWords) * 4;
            if (offset > size) return;
        }

        size_t payloadEnd = size;
        if (hasPadding) {
            if (payloadEnd <= offset) return;
            const uint8_t padLen = raw[payloadEnd - 1];
            if (padLen == 0 || padLen > payloadEnd - offset) return;
            payloadEnd -= padLen;
        }

        if (payloadEnd <= offset) return;

        if (onAudioPacket_) {
            onAudioPacket_(raw + offset, payloadEnd - offset, rtpTs);
        }
    });
}

void StreamSession::setupDataChannels(const AppConfig& config) {
    (void)config;

    // 1. "control" (protocol: controlV1, ordered)
    {
        rtc::DataChannelInit init;
        init.protocol = "controlV1";
        controlDc_ = pc_->createDataChannel("control", init);
        controlDc_->onOpen([this]() {
            if (stopRequested_.load()) return;
            LOG_INFO("WebRTC", "Control data channel open");
            if (handshakeDone_.load()) {
                sendControlAuthorization();
                if (!gamepadAnnounced_[0]) {
                    sendGamepadChanged(0, true);
                    gamepadAnnounced_[0] = true;
                }
            }
        });
        controlDc_->onMessage([this](rtc::message_variant data) {
            if (stopRequested_.load()) return;
            if (std::holds_alternative<std::string>(data)) {
                LOG_DEBUG("ControlDC", std::get<std::string>(data));
            }
        });
    }

    // 2. "message" (protocol: messageV1, ordered)
    {
        rtc::DataChannelInit init;
        init.protocol = "messageV1";
        messageDc_ = pc_->createDataChannel("message", init);
        messageDc_->onOpen([this]() {
            if (stopRequested_.load()) return;
            LOG_INFO("WebRTC", "Message data channel open; sending handshake");
            sendMessageChannelHandshake();
        });
        messageDc_->onMessage([this](rtc::message_variant data) {
            if (stopRequested_.load()) return;
            if (std::holds_alternative<std::string>(data)) {
                handleMessageChannelText(std::get<std::string>(data));
            }
        });
    }

    // 3. "input" (protocol: 1.0, optional unordered SCTP for zero head-of-line blocking)
    {
        rtc::DataChannelInit init;
        init.protocol = "1.0";
        init.reliability.unordered = config.input.unorderedInput;
        inputDc_ = pc_->createDataChannel("input", init);
        const bool isUnordered = init.reliability.unordered;
        inputDc_->onOpen([this, isUnordered]() {
            if (stopRequested_.load()) return;
            LOG_INFO("WebRTC", std::string("Input data channel open (") +
                                   (isUnordered ? "unordered / zero HoL" : "ordered") + ")");
        });
        inputDc_->onMessage([this](rtc::message_variant data) {
            if (stopRequested_.load()) return;
            if (!std::holds_alternative<rtc::binary>(data)) return;

            const auto& bin = std::get<rtc::binary>(data);
            if (bin.empty()) return;

            const auto* raw = reinterpret_cast<const uint8_t*>(bin.data());
            const size_t size = bin.size();

            if (auto vib = InputPacketBuilder::parseVibrationReport(raw, size); vib.has_value()) {
                if (onRumble_) {
                    onRumble_(*vib);
                }
                return;
            }

            if (auto meta = InputPacketBuilder::parseServerMetadataReport(raw, size); meta.has_value()) {
                LOG_INFO("InputDC", "Server video metadata: " + std::to_string(meta->width) + "x" +
                                        std::to_string(meta->height));
            }
        });
    }

    // 4. "chat" (protocol: chatV1, ordered)
    {
        rtc::DataChannelInit init;
        init.protocol = "chatV1";
        chatDc_ = pc_->createDataChannel("chat", init);
        chatDc_->onOpen([this]() {
            if (stopRequested_.load()) return;
            LOG_INFO("WebRTC", "Chat data channel open");
        });
        chatDc_->onMessage([this](rtc::message_variant data) {
            if (stopRequested_.load()) return;
            if (std::holds_alternative<std::string>(data)) {
                LOG_DEBUG("ChatDC", std::get<std::string>(data));
            }
        });
    }
}

void StreamSession::sendMessageChannelHandshake() {
    auto dc = messageDc_;
    if (!dc || !dc->isOpen()) {
        return;
    }

    nlohmann::json handshake = {
        {"type", "Handshake"},
        {"version", "messageV1"},
        {"id", generateUuidV4()},
        {"cv", "0"},
    };
    try {
        dc->send(handshake.dump());
    } catch (const std::exception& e) {
        LOG_ERROR("MessageDC", std::string("Failed to send handshake: ") + e.what());
    }
}

void StreamSession::sendMessageChannelConfig(const AppConfig& config) {
    auto dc = messageDc_;
    if (!dc || !dc->isOpen()) {
        return;
    }

    auto sendMsg = [&dc](const std::string& target, const nlohmann::json& contentObj) {
        nlohmann::json envelope = {
            {"type", "Message"},
            {"id", generateUuidV4()},
            {"target", target},
            {"content", contentObj.dump()},
        };
        try {
            dc->send(envelope.dump());
        } catch (const std::exception& e) {
            LOG_WARN("MessageDC", "Failed sending " + target + ": " + e.what());
        }
    };

    // System UI configuration
    sendMsg("/streaming/systemUi/configuration", {
        {"version", {0, 2, 0}},
        {"systemUis", {10, 19, 31, 27, 32, -41}},
    });

    // Client app install ID
    sendMsg("/streaming/properties/clientappinstallidchanged", {
        {"clientAppInstallId", generateUuidV4()},
    });

    // Landscape orientation
    sendMsg("/streaming/characteristics/orientationchanged", {
        {"orientation", 0},
    });

    // Touch input disabled (desktop)
    sendMsg("/streaming/characteristics/touchinputenabledchanged", {
        {"touchInputEnabled", false},
    });

    // Stream dimensions & custom resolution capability (1440p / 1080p / 720p)
    const auto [width, height] = resolutionDimensions(config.video.resolution);
    sendMsg("/streaming/characteristics/dimensionschanged", {
        {"horizontal", width},
        {"vertical", height},
        {"preferredWidth", width},
        {"preferredHeight", height},
        {"safeAreaLeft", 0},
        {"safeAreaTop", 0},
        {"safeAreaRight", width},
        {"safeAreaBottom", height},
        {"supportsCustomResolution", true},
    });

    // Device capabilities
    sendMsg("/streaming/characteristics/clientdevicecapabilities", nlohmann::json::object());
}

void StreamSession::handleMessageChannelText(const std::string& text) {
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(text);
    } catch (const std::exception& e) {
        LOG_WARN("MessageDC", std::string("Invalid JSON on message channel: ") + e.what());
        return;
    }

    const std::string type = j.value("type", "");
    if (type == "HandshakeAck") {
        LOG_INFO("MessageDC", "Received HandshakeAck from Xbox");
        bool expected = false;
        if (!handshakeDone_.compare_exchange_strong(expected, true)) {
            return;
        }

        // Authorize control channel, announce gamepad 0, push message channel config
        sendControlAuthorization();
        sendGamepadChanged(0, true);
        gamepadAnnounced_[0] = true;
        sendMessageChannelConfig(activeConfig_);

        // Send initial ClientMetadata on input channel if already open (otherwise inputLoopThread sends it)
        auto inDc = inputDc_;
        if (inDc && inDc->isOpen()) {
            const auto metaPkt = InputPacketBuilder::buildClientMetadata(++inputSeq_, steadyNowMs(), 1);
            try {
                inDc->send(reinterpret_cast<const std::byte*>(metaPkt.data()), metaPkt.size());
            } catch (const std::exception& e) {
                LOG_WARN("InputDC", std::string("Failed sending initial ClientMetadata: ") + e.what());
                inputSeq_ = 0;
            }
        }

        // Request an immediate IDR keyframe so video starts cleanly
        requestKeyframe(true);

        if (stopRequested_.load()) {
            return;
        }

        // Launch input polling loop (default 125 Hz) and 30s GSSV keepalive loop
        const uint32_t pollingHz = std::clamp(activeConfig_.input.pollingRateHz, 30u, 250u);
        if (!inputThread_.joinable()) {
            inputThread_ = std::thread(&StreamSession::inputLoopThread, this, pollingHz);
        }
        if (!keepaliveThread_.joinable()) {
            keepaliveThread_ = std::thread(&StreamSession::keepaliveLoopThread, this);
        }

        setState(SessionState::Streaming, "Streaming");
    } else if (type == "TransactionStart") {
        const std::string id = j.value("id", "");
        const std::string target = j.value("target", "");
        const std::string content = j.contains("content")
                                        ? (j["content"].is_string() ? j["content"].get<std::string>() : j["content"].dump())
                                        : std::string{};
        LOG_INFO("MessageDC", "TransactionStart target=" + target +
                                  (content.empty() ? "" : (" content=" + content)));

        auto dc = messageDc_;
        if (target.find("serverInitiatedDisconnect") != std::string::npos) {
            std::string reason;
            if (!content.empty()) {
                try {
                    const auto cj = nlohmann::json::parse(content);
                    if (cj.is_object()) {
                        reason = cj.value("reason", "");
                    }
                } catch (...) {
                }
            }
            if (dc && dc->isOpen()) {
                nlohmann::json ack = {
                    {"type", "TransactionComplete"},
                    {"id", id},
                    {"content", "{}"},
                };
                try {
                    dc->send(ack.dump());
                } catch (...) {
                }
            }
            stopRequested_.store(true);
            const std::string msg = reason.empty()
                                        ? "Disconnected by Xbox console"
                                        : ("Disconnected by Xbox console (" + reason + ")");
            setState(SessionState::Disconnected, msg);
        } else if (dc && dc->isOpen()) {
            nlohmann::json ack = {
                {"type", "TransactionComplete"},
                {"id", id},
                {"content", "{}"},
            };
            try {
                dc->send(ack.dump());
            } catch (...) {
            }
        }
    } else if (type == "Message") {
        const std::string target = j.value("target", "");
        if (target != "/streaming/mouse/cursor") {
            LOG_DEBUG("MessageDC", "Message target=" + target);
        }
    }
}

void StreamSession::sendControlAuthorization() {
    auto dc = controlDc_;
    if (!dc || !dc->isOpen()) {
        return;
    }

    nlohmann::json authMsg = {
        {"message", "authorizationRequest"},
        {"accessKey", kXboxControlAccessKey},
    };
    try {
        dc->send(authMsg.dump());
        LOG_INFO("ControlDC", "Sent control channel authorization");
    } catch (const std::exception& e) {
        LOG_ERROR("ControlDC", std::string("Failed to send control authorization: ") + e.what());
    }
}

void StreamSession::sendGamepadChanged(uint8_t index, bool added) {
    auto dc = controlDc_;
    if (!dc || !dc->isOpen()) {
        return;
    }

    nlohmann::json msg = {
        {"message", "gamepadChanged"},
        {"gamepadIndex", static_cast<int>(index)},
        {"wasAdded", added},
    };
    try {
        dc->send(msg.dump());
    } catch (const std::exception& e) {
        LOG_WARN("ControlDC", std::string("Failed to send gamepadChanged: ") + e.what());
    }
}

void StreamSession::inputLoopThread(uint32_t pollingRateHz) {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#elif defined(__APPLE__)
    pthread_setname_np("xcited-input");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), "xcited-input");
    const long tid = ::syscall(SYS_gettid);
    if (tid > 0) {
        (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(tid), -5);
    }
#endif
    const uint32_t clampedHz = std::clamp(pollingRateHz, 30u, 250u);
    const auto period = std::chrono::microseconds(1'000'000 / clampedHz);
    auto nextTick = std::chrono::steady_clock::now();

    int guideHoldTicksRemaining = 0;
    std::vector<GamepadState> lastSentGamepads;
    std::vector<GamepadState> activeGamepads;
    std::vector<MouseInputEvent> mouseEvents;
    std::vector<KeyboardInputEvent> keyboardEvents;
    std::vector<VideoFrameMetadata> metadataFrames;
    lastSentGamepads.reserve(4);
    activeGamepads.reserve(4);
    mouseEvents.reserve(16);
    keyboardEvents.reserve(16);
    metadataFrames.reserve(8);
    double lastInputSendMs = 0.0;

    auto gamepadsEqual = [](const std::vector<GamepadState>& a, const std::vector<GamepadState>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            const auto& x = a[i];
            const auto& y = b[i];
            if (x.index != y.index || x.connected != y.connected ||
                x.a != y.a || x.b != y.b || x.x != y.x || x.y != y.y ||
                x.view != y.view || x.menu != y.menu || x.nexus != y.nexus ||
                x.dpadUp != y.dpadUp || x.dpadDown != y.dpadDown ||
                x.dpadLeft != y.dpadLeft || x.dpadRight != y.dpadRight ||
                x.leftShoulder != y.leftShoulder || x.rightShoulder != y.rightShoulder ||
                x.leftThumb != y.leftThumb || x.rightThumb != y.rightThumb ||
                x.leftThumbX != y.leftThumbX || x.leftThumbY != y.leftThumbY ||
                x.rightThumbX != y.rightThumbX || x.rightThumbY != y.rightThumbY ||
                x.leftTrigger != y.leftTrigger || x.rightTrigger != y.rightTrigger) {
                return false;
            }
        }
        return true;
    };

    while (!stopRequested_.load()) {
        nextTick += period;

        if (keyframeReqPending_.exchange(false)) {
            requestKeyframe(true);
        }

        auto inDc = inputDc_;
        if (!inDc || !inDc->isOpen()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            nextTick = std::chrono::steady_clock::now();
            continue;
        }

        const double nowMs = steadyNowMs();

        // Ensure ClientMetadata is sent first on the input channel
        if (inputSeq_ == 0) {
            const auto metaPkt = InputPacketBuilder::buildClientMetadata(++inputSeq_, nowMs, 1);
            try {
                inDc->send(reinterpret_cast<const std::byte*>(metaPkt.data()), metaPkt.size());
            } catch (const std::exception& e) {
                LOG_WARN("InputDC", std::string("Failed sending ClientMetadata: ") + e.what());
                inputSeq_ = 0;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
        }

        // Poll gamepads and synchronize connected state with control channel (zero per-tick allocations)
        activeGamepads.clear();
        if (onGamepadPoll_) {
            auto polled = onGamepadPoll_();
            for (auto& gp : polled) {
                if (gp.index < gamepadAnnounced_.size()) {
                    if (gp.connected && !gamepadAnnounced_[gp.index]) {
                        sendGamepadChanged(gp.index, true);
                        gamepadAnnounced_[gp.index] = true;
                    } else if (!gp.connected && gamepadAnnounced_[gp.index]) {
                        sendGamepadChanged(gp.index, false);
                        gamepadAnnounced_[gp.index] = false;
                    }
                }
                if (gp.connected) {
                    activeGamepads.push_back(gp);
                }
            }
        }

        // Inject Guide (Nexus) button pulse for ~100ms when triggered via hotkey/UI
        if (guidePulsePending_.exchange(false)) {
            guideHoldTicksRemaining = std::max(1, static_cast<int>(clampedHz / 10));
        }
        if (guideHoldTicksRemaining > 0) {
            --guideHoldTicksRemaining;
            bool foundSlot0 = false;
            for (auto& gp : activeGamepads) {
                if (gp.index == 0) {
                    gp.nexus = true;
                    foundSlot0 = true;
                    break;
                }
            }
            if (!foundSlot0) {
                GamepadState synthetic{};
                synthetic.index = 0;
                synthetic.connected = true;
                synthetic.nexus = true;
                activeGamepads.push_back(synthetic);
            }
        }

        // Drain queued mouse, keyboard, and frame-latency metadata events
        mouseEvents.clear();
        keyboardEvents.clear();
        metadataFrames.clear();
        {
            std::lock_guard<std::mutex> lock(inputQueueMutex_);
            mouseEvents.swap(mouseQueue_);
            keyboardEvents.swap(keyboardQueue_);
            metadataFrames.swap(metadataQueue_);
        }

        const bool gamepadChanged = !gamepadsEqual(activeGamepads, lastSentGamepads);
        const bool heartbeatDue = (!activeGamepads.empty() && (nowMs - lastInputSendMs) >= 32.0);
        const bool shouldSend = !metadataFrames.empty() || !mouseEvents.empty() ||
                                !keyboardEvents.empty() || gamepadChanged || heartbeatDue;

        if (shouldSend && inDc->bufferedAmount() < 65536) {
            const auto report = InputPacketBuilder::buildInputReport(
                ++inputSeq_, nowMs, metadataFrames, activeGamepads, mouseEvents, keyboardEvents);
            try {
                inDc->send(reinterpret_cast<const std::byte*>(report.data()), report.size());
                lastSentGamepads = activeGamepads;
                lastInputSendMs = nowMs;
            } catch (const std::exception& e) {
                LOG_DEBUG("InputDC", std::string("Input report send error: ") + e.what());
            }
        }

        const auto nowTp = std::chrono::steady_clock::now();
        if (nextTick > nowTp) {
            std::this_thread::sleep_until(nextTick);
        } else if (nowTp - nextTick > std::chrono::milliseconds(50)) {
            nextTick = nowTp;
        }
    }
}

void StreamSession::keepaliveLoopThread() {
    constexpr int kKeepaliveIntervalMs = 30'000;
    constexpr int kStatsRefreshIntervalMs = 1'000;
    constexpr int kStepMs = 200;

    int keepaliveElapsedMs = 0;
    int statsElapsedMs = 0;

    while (!stopRequested_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kStepMs));
        if (stopRequested_.load()) {
            break;
        }

        statsElapsedMs += kStepMs;
        if (statsElapsedMs >= kStatsRefreshIntervalMs) {
            statsElapsedMs = 0;
            auto pc = pc_;
            if (pc) {
                try {
                    if (auto rtt = pc->rtt(); rtt.has_value()) {
                        std::lock_guard<std::mutex> lock(statsMutex_);
                        lastRttMs_ = static_cast<double>(rtt->count());
                    }
                    rtc::Candidate localCand;
                    rtc::Candidate remoteCand;
                    if (pc->getSelectedCandidatePair(&localCand, &remoteCand)) {
                        std::string candType = candidateTypeToString(localCand.type());
                        if (!candType.empty()) {
                            std::lock_guard<std::mutex> lock(statsMutex_);
                            activeCandidateType_ = std::move(candType);
                        }
                    }
                } catch (...) {
                }
            }
        }

        keepaliveElapsedMs += kStepMs;
        if (keepaliveElapsedMs >= kKeepaliveIntervalMs) {
            keepaliveElapsedMs = 0;
            if (!sessionHandle_.sessionPath.empty() && !sessionHandle_.token.empty()) {
                if (!gssv_.sendKeepalive(sessionHandle_, activeConfig_.video)) {
                    LOG_WARN("Session", "GSSV keepalive request failed");
                }
            }
        }
    }
}

void StreamSession::setState(SessionState s, const std::string& msg) {
    const SessionState prev = state_.load();
    if (prev == SessionState::Streaming &&
        s != SessionState::Streaming &&
        s != SessionState::Disconnected &&
        s != SessionState::Error) {
        return;
    }
    state_.store(s);
    {
        std::lock_guard<std::mutex> lock(statusMutex_);
        statusText_ = msg;
    }
    LOG_INFO("Session", msg);
    if (onState_) {
        onState_(s, msg);
    }
}

} // namespace xcited
