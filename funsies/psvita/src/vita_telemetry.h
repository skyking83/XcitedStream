#pragma once

#include "vita_thread.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

namespace xcited::vita {

struct VitaTelemetrySample {
    double uptimeSec = 0.0;
    bool inStream = false;
    std::string consoleName;
    std::string sessionState;
    int wifiRssi = -1;

    // Video pipeline
    uint32_t width = 0;
    uint32_t height = 0;
    double decodeFps = 0.0;
    double renderFps = 0.0;
    double renderMaxGapMs = 0.0;
    double decLastMs = 0.0;
    double decAvgMs = 0.0;
    double decMaxMs = 0.0;
    double frameArrivalMaxGapMs = 0.0;
    uint32_t queueDepth = 0;
    uint64_t queueDrops = 0;
    uint64_t framesDecoded = 0;
    uint64_t framesPublished = 0;
    uint64_t framesAssembled = 0;
    uint64_t framesDropped = 0;
    uint64_t gapDrops = 0;
    uint64_t awaitingIdrDrops = 0;
    bool awaitingKeyframe = false;

    // Network / RTP / NACK
    double bitrateMbps = 0.0;
    uint32_t targetKbps = 0;
    uint32_t rembMbps = 0;
    uint64_t packetsRx = 0;
    uint64_t packetsLost = 0;
    double loss1sPct = 0.0;
    double jitterMs = 0.0;
    uint64_t nacksSent = 0;
    uint64_t nacksRecovered = 0;
    uint64_t idrRequests = 0;
    double maxUdpGapMs = 0.0;
    uint32_t maxUdpBurst = 0;
    std::string iceType;

    // Audio
    double audioBufMs = 0.0;
    uint64_t audioUnderruns = 0;
    uint64_t audioPackets = 0;
};

// Ultra-lightweight read-only LAN HTTP server (Core 0, low priority) exposing:
//   GET /stats   -> Live JSON snapshot of all video/audio/network metrics
//   GET /history -> Last 60 seconds of 1 Hz JSON snapshots (spot exact lag spikes!)
//   GET /log     -> Live tail of xcited_vita.log + updater_helper.log
class VitaTelemetryServer {
public:
    VitaTelemetryServer() = default;
    ~VitaTelemetryServer();

    bool start(uint16_t port = 9876);
    void stop();
    bool restart() { stop(); return start(port_); }

    // Push a 1 Hz telemetry sample from the main loop (O(1), minimal lock time)
    void recordSample(const VitaTelemetrySample& sample);

    uint16_t port() const { return port_; }
    bool isRunning() const { return running_.load(std::memory_order_relaxed); }

private:
    void serverLoop();
    std::string buildHttpResponse(const std::string& path) const;

    uint16_t port_ = 9876;
    std::atomic<bool> running_{false};
    int listenSock_ = -1;
    VitaThread thread_;

    mutable std::mutex mutex_;
    VitaTelemetrySample latest_{};
    std::deque<VitaTelemetrySample> history_;
};

} // namespace xcited::vita
