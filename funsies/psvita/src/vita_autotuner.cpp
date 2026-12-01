#include "vita_autotuner.h"
#include "vita_net_init.h"
#include "core/logger.h"

#include <psp2/kernel/threadmgr.h>
#include <psp2/net/net.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <vector>

namespace xcited::vita {

namespace {
constexpr const char* kConfigPath = "ux0:data/XcitedStream/config.json";

double measureTcpConnectMs(const char* host, uint16_t port) {
    const int rid = sceNetResolverCreate("XcitedTuneDns", nullptr, 0);
    if (rid < 0) return -1.0;
    SceNetInAddr addr{};
    const int r = sceNetResolverStartNtoa(rid, host, &addr, 0, 0, 0);
    sceNetResolverDestroy(rid);
    if (r < 0) return -1.0;

    const int s = sceNetSocket("XcitedTuneTcp", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, SCE_NET_IPPROTO_TCP);
    if (s < 0) return -1.0;

    SceNetSockaddrIn sa{};
    sa.sin_len = sizeof(sa);
    sa.sin_family = SCE_NET_AF_INET;
    sa.sin_addr = addr;
    sa.sin_port = sceNetHtons(port);

    const auto t0 = std::chrono::steady_clock::now();
    const int rc = sceNetConnect(s, reinterpret_cast<SceNetSockaddr*>(&sa), sizeof(sa));
    const auto t1 = std::chrono::steady_clock::now();
    sceNetSocketClose(s);

    if (rc < 0) return -1.0;
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}
} // namespace

bool loadVitaSettings(VitaPersistedSettings& out) {
    std::ifstream ifs(kConfigPath);
    if (!ifs.is_open()) return false;
    try {
        nlohmann::json j;
        ifs >> j;
        out.maxBitrateKbps = std::clamp<uint32_t>(j.value("maxBitrateKbps", 6000u), 3000u, 15000u);
        out.jitterBufferMaxFrames = std::clamp(j.value("jitterBufferMaxFrames", 2), 1, 3);
        out.enableRtcpNack = j.value("enableRtcpNack", true);
        out.touchMode = (j.value("touchMode", 0) == 1) ? TouchShoulderMode::FrontCorners4Zone
                                                       : TouchShoulderMode::RearTouch4Zone;
        out.audioVolume = std::clamp(j.value("audioVolume", 1.0f), 0.0f, 1.0f);
        out.showPerfHud = j.value("showPerfHud", true);
        out.autoCheckUpdates = j.value("autoCheckUpdates", true);
        out.autoTunedOnce = j.value("autoTunedOnce", false);
        return true;
    } catch (...) {
        return false;
    }
}

bool saveVitaSettings(const VitaPersistedSettings& in) {
    ensureDataDir();
    nlohmann::json j = {
        {"maxBitrateKbps", in.maxBitrateKbps},
        {"jitterBufferMaxFrames", in.jitterBufferMaxFrames},
        {"enableRtcpNack", in.enableRtcpNack},
        {"touchMode", in.touchMode == TouchShoulderMode::FrontCorners4Zone ? 1 : 0},
        {"audioVolume", in.audioVolume},
        {"showPerfHud", in.showPerfHud},
        {"autoCheckUpdates", in.autoCheckUpdates},
        {"autoTunedOnce", in.autoTunedOnce},
    };
    std::ofstream ofs(kConfigPath, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << j.dump(2);
    return ofs.good();
}

VitaAutoTuneResult runVitaAutoTune(VitaPersistedSettings& settings) {
    VitaAutoTuneResult res;

    // 1. Sample live PS Vita 2.4 GHz Wi-Fi RSSI % over 5 readings
    int rssiSum = 0;
    int rssiCount = 0;
    for (int i = 0; i < 5; ++i) {
        const int r = getWifiRssiPercent();
        if (r >= 0) {
            rssiSum += r;
            rssiCount++;
        }
        sceKernelDelayThread(40 * 1000);
    }
    res.wifiRssiPct = (rssiCount > 0) ? (rssiSum / rssiCount) : -1;

    // 2. Measure 3 live TCP handshakes to Xbox/Microsoft edge for Wi-Fi latency & stability
    std::vector<double> rtts;
    for (int i = 0; i < 3; ++i) {
        const double ms = measureTcpConnectMs("login.live.com", 443);
        if (ms > 0.0) rtts.push_back(ms);
        sceKernelDelayThread(30 * 1000);
    }
    if (!rtts.empty()) {
        std::sort(rtts.begin(), rtts.end());
        res.pingMs = rtts[rtts.size() / 2]; // median
    }

    // 3. Pick optimal Vita 2.4 GHz Wi-Fi bitrate + jitter buffer tier
    // PS Vita's 2.4 GHz 802.11n radio hits MAC retry cliffs above ~5.5-6 Mbps;
    // 5-6 Mbps gives razor-sharp 960x544 clarity with locked 60 FPS!
    if (res.wifiRssiPct >= 85 && (res.pingMs <= 0.0 || res.pingMs < 55.0)) {
        res.recommendedBitrateKbps = 6000;
        res.recommendedJitterFrames = 1;
    } else if (res.wifiRssiPct >= 65) {
        res.recommendedBitrateKbps = 5000;
        res.recommendedJitterFrames = 2;
    } else if (res.wifiRssiPct >= 45) {
        res.recommendedBitrateKbps = 4000;
        res.recommendedJitterFrames = 2;
    } else if (res.wifiRssiPct >= 0) {
        res.recommendedBitrateKbps = 3500;
        res.recommendedJitterFrames = 3;
    } else {
        // Fallback when RSSI unavailable
        res.recommendedBitrateKbps = 5000;
        res.recommendedJitterFrames = 2;
    }

    settings.maxBitrateKbps = res.recommendedBitrateKbps;
    settings.jitterBufferMaxFrames = res.recommendedJitterFrames;
    settings.enableRtcpNack = true;
    settings.autoTunedOnce = true;
    saveVitaSettings(settings);

    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "Auto-Tuned: %u Mbps, %d-frame jitter (Wi-Fi %d%%, RTT %.0fms)",
                  res.recommendedBitrateKbps / 1000u,
                  res.recommendedJitterFrames,
                  res.wifiRssiPct,
                  res.pingMs);
    res.summary = buf;
    res.ok = true;
    LOG_INFO("VitaAutoTune", res.summary);
    return res;
}

} // namespace xcited::vita
