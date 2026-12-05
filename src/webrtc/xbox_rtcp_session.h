#pragma once

#include <rtc/rtcpreceivingsession.hpp>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace xcited {

struct RtcpSessionMetrics {
    uint64_t nacksSent = 0;
    uint64_t packetsRecovered = 0;
    uint64_t rrSent = 0;
    uint64_t rembSent = 0;
    uint64_t pliSent = 0;
    uint32_t targetBitrateBps = 0;
};

// Custom RTCP MediaHandler for Xbox Series X WebRTC video streams:
// - Accurate RFC 3550 Receiver Reports (RR) with real extended seqno, loss, jitter, and DLSR
// - High-bitrate RTCP REMB feedback (goog-remb) nudging Xbox's encoder to max LAN bitrate
// - RFC 4585 Generic NACK (PT=205, FMT=1) for 1-2 ms LAN packet loss recovery without IDR stalls
// - RFC 4585 PLI (PT=206, FMT=1) for on-demand keyframe requests
class XboxRtcpSession final : public rtc::RtcpReceivingSession {
public:
    explicit XboxRtcpSession(uint32_t initialTargetBitrateBps = 35'000'000, bool enableNack = true);
    ~XboxRtcpSession() override = default;

    void incoming(rtc::message_vector& messages, const rtc::message_callback& send) override;
    bool requestKeyframe(const rtc::message_callback& send) override;
    bool requestBitrate(unsigned int bitrate, const rtc::message_callback& send) override;

    void setTargetBitrateBps(uint32_t bps);
    void setNackEnabled(bool enabled) { nackEnabled_.store(enabled); }
    void reset();

    RtcpSessionMetrics getMetrics() const;

    // RFC 4585 Generic NACK PID + 16-bit BLP packer (wraparound-safe, exposed for unit testing)
    static std::vector<std::pair<uint16_t, uint16_t>> packNackFcis(const std::vector<uint16_t>& missingSeqs);

private:
    struct MissingPacket {
        double firstSeenMs = 0.0;
        double lastNackMs = 0.0;
        uint8_t nackCount = 0;
    };

    void sendAccurateRr(const rtc::message_callback& send, double nowMs);
    void sendRembNow(const rtc::message_callback& send, uint32_t bitrateBps);
    void processAndSendNacks(const rtc::message_callback& send, double nowMs);
    static double steadyNowMs();

    mutable std::mutex mutex_;
    std::atomic<bool> nackEnabled_{true};

    bool hasSeq_ = false;
    uint16_t baseSeq_ = 0;
    uint16_t highestSeq_ = 0;
    uint16_t seqCycles_ = 0;
    uint64_t totalReceived_ = 0;

    // Interval loss tracking for RR fractionLost
    uint64_t lastRrExpected_ = 0;
    uint64_t lastRrReceived_ = 0;

    // Jitter tracking (90 kHz clock)
    bool hasLastArrival_ = false;
    double lastArrivalMs_ = 0.0;
    uint32_t lastRtpTs_ = 0;
    double jitter90k_ = 0.0;

    // SR / REMB timing & turbo startup ramp + dynamic loss-aware congestion guard
    bool hasSr_ = false;
    double lastSrRecvMs_ = 0.0;
    double firstPacketMs_ = 0.0;
    double lastPeriodicFeedbackMs_ = 0.0;
    bool initialRembSent_ = false;
    double rembScale_ = 1.0;          // 0.50..1.00 dynamic congestion protection multiplier
    uint32_t cleanIntervals_ = 0;     // Consecutive low-loss 1s intervals for smooth ramp-back

    // Missing sequence numbers awaiting NACK recovery
    std::map<uint16_t, MissingPacket> missingSeqs_;

    // Telemetry counters
    uint64_t nacksSent_ = 0;
    uint64_t packetsRecovered_ = 0;
    uint64_t rrSent_ = 0;
    uint64_t rembSent_ = 0;
    uint64_t pliSent_ = 0;
};

} // namespace xcited
