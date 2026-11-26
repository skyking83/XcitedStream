#pragma once

#include <cstdint>
#include <vector>
#include <functional>
#include <map>
#include <chrono>
#include <mutex>

namespace xcited {

struct AssembledVideoFrame {
    std::vector<uint8_t> annexBData; // Start-code (00 00 00 01) prefixed NAL units
    uint32_t rtpTimestamp = 0;
    bool isKeyframe = false;
    bool hadPacketLoss = false;
    double firstPacketArrivalMs = 0.0;
};

struct RtpMetrics {
    uint64_t packetsReceived = 0;
    uint64_t packetsLost = 0;
    uint64_t bytesReceived = 0;
    uint64_t framesAssembled = 0;
    uint64_t framesDropped = 0;
    double jitterMs = 0.0;
};

class H264RtpDepacketizer {
public:
    using FrameCallback = std::function<void(AssembledVideoFrame&&)>;
    using KeyframeRequestCallback = std::function<void()>;

    void setFrameCallback(FrameCallback cb) { onFrame_ = std::move(cb); }
    void setKeyframeRequestCallback(KeyframeRequestCallback cb) { onKeyframeRequest_ = std::move(cb); }
    void setLowLatencyMode(bool lowLatency, int maxBufferFrames = 2);

    void reset();
    // Feed raw RTP packet bytes (including 12+ byte RTP header)
    void pushRtpPacket(const uint8_t* data, size_t size);

    RtpMetrics getMetrics() const {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        return metrics_;
    }

private:
    struct PendingFrame {
        uint32_t rtpTimestamp = 0;
        std::map<uint16_t, std::vector<uint8_t>> packets; // seq -> RTP payload
        bool markerReceived = false;
        double firstArrivalMs = 0.0;
        uint16_t minSeq = 0;
        uint16_t maxSeq = 0;
    };

    void flushFrame(PendingFrame& pf, bool hadGap);
    void emitNal(std::vector<uint8_t>& out, const uint8_t* data, size_t size, bool& isKeyframe);
    void checkAndEmitReadyFrames();
    double nowMs() const;

    FrameCallback onFrame_;
    KeyframeRequestCallback onKeyframeRequest_;

    bool lowLatency_ = true;
    int maxBufferFrames_ = 2;
    bool hasSeq_ = false;
    uint16_t lastSeq_ = 0;
    bool awaitingKeyframe_ = true;
    double lastKeyframeReqMs_ = 0.0;

    // Cached SPS / PPS for prepending to IDR frames
    std::vector<uint8_t> cachedSps_;
    std::vector<uint8_t> cachedPps_;

    // RTP jitter calculation (RFC 3550)
    bool hasLastArrival_ = false;
    double lastArrivalMs_ = 0.0;
    uint32_t lastRtpTs_ = 0;
    double jitterSamples_ = 0.0;

    std::map<uint32_t, PendingFrame> pendingFrames_;
    std::vector<uint8_t> fuaBuffer_;
    bool fuaActive_ = false;
    uint8_t fuaNalHeader_ = 0;

    mutable std::mutex metricsMutex_;
    RtpMetrics metrics_{};
};

} // namespace xcited
