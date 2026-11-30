#pragma once

#include "core/types.h"
#include "vita_input.h"

#include <string>

namespace xcited::vita {

struct VitaPersistedSettings {
    uint32_t maxBitrateKbps = 6000;
    int jitterBufferMaxFrames = 2;
    bool enableRtcpNack = true;
    TouchShoulderMode touchMode = TouchShoulderMode::RearTouch4Zone;
    float audioVolume = 1.0f;
    bool showPerfHud = true;
    bool autoCheckUpdates = true;
    bool autoTunedOnce = false;
};

struct VitaAutoTuneResult {
    bool ok = false;
    int wifiRssiPct = -1;
    double pingMs = 0.0;
    uint32_t recommendedBitrateKbps = 6000;
    int recommendedJitterFrames = 2;
    std::string summary;
};

bool loadVitaSettings(VitaPersistedSettings& out);
bool saveVitaSettings(const VitaPersistedSettings& in);

// Probes PS Vita Wi-Fi RSSI % + live network RTT and tunes bitrate & jitter buffer automatically.
VitaAutoTuneResult runVitaAutoTune(VitaPersistedSettings& settings);

} // namespace xcited::vita
