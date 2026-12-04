#pragma once

#include "core/types.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <cstdint>
#include <string>
#include <vector>

namespace xcited {

struct HostProbeResult {
    std::string consoleName = "Xbox Console";
    std::string consoleType = "XboxSeriesX";
    std::string powerState = "Unknown";
    bool isSeriesConsole = true;
    bool outOfHomeWan = false;
    bool hasKnownConsole = false;
};

struct ClientProbeResult {
    std::string gpuName;
    bool isNvidiaRtx = false;
    bool hardwareNvdec = false;
    bool tearingSupported = false;
    uint32_t displayWidth = 1920;
    uint32_t displayHeight = 1080;
    uint32_t displayRefreshHz = 60;
    bool isUltrawide = false;
    bool hasGameInput = false;
    int connectedGamepads = 0;
    bool wasapi48kAvailable = true;

    // Steam Deck / Steam Frame / Linux hardware & session metadata
    bool isSteamDeck = false;
    std::string steamDeckModel; // "Steam Deck OLED", "Steam Deck LCD", or ""
    bool isSteamFrame = false;  // Valve Steam Frame (Snapdragon 8 Gen 3 ARM64 SteamOS VR/Theater)
    bool isDocked = false;
    bool isGameMode = false;
};

struct NetworkProbeResult {
    std::string adapterName = "Unknown";
    bool isWiredEthernet = false;
    bool isWifi = false;
    uint64_t linkSpeedMbps = 0;
    int wifiSignalDbm = 0;            // e.g. -33 dBm on Linux iw; 0 when unavailable
    double signalingRttMs = 0.0;
    double signalingJitterMs = 0.0;
    double signalingLossPct = 0.0;
    bool probeSucceeded = false;

    // Optional live/recent WebRTC media-plane telemetry if a session has run
    bool hasWebRtcStats = false;
    std::string iceCandidateType;
    double webrtcRttMs = 0.0;
    double webrtcJitterMs = 0.0;
    double webrtcLossPct = 0.0;
};

struct TuningDecision {
    std::string setting;
    std::string value;
    std::string reason;
};

struct AutoTuneReport {
    bool completed = false;
    std::string summaryTier; // e.g. "LAN 1440p Reference", "LAN 1080p Ultra-Low Latency", "WAN Adaptive"
    int overallScore = 0;    // 0..100 readiness score
    HostProbeResult host;
    ClientProbeResult client;
    NetworkProbeResult network;
    AppConfig recommendedConfig;
    std::vector<TuningDecision> decisions;
};

struct AutoTuneInputs {
#ifdef _WIN32
    HWND hwnd = nullptr;
#endif
    void* nativeWindowHandle = nullptr;
    std::string gpuAdapterName;
    bool hardwareDecodeActive = false;
    bool tearingSupported = false;
    bool hasGameInput = false;
    int connectedGamepads = 0;

    // Optional live display mode overrides (used by SDL2 on Linux / SteamOS)
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    uint32_t displayRefreshHz = 0;

    bool hasConsole = false;
    ConsoleInfo targetConsole;
    std::string gssvBaseUri;

    bool hasWebRtcStats = false;
    StreamStats recentStats;
};

class AutoTuner {
public:
    // Executes real live client display/GPU/audio + network adapter + GSSV latency probes
    // and produces a complete AutoTuneReport with recommended AppConfig.
    static AutoTuneReport runFullSuite(const AutoTuneInputs& inputs, const AppConfig& baseConfig);

    // Pure deterministic recommendation engine (exposed for thorough unit testing across scenarios)
    static AutoTuneReport computeRecommendations(const HostProbeResult& host,
                                                 const ClientProbeResult& client,
                                                 const NetworkProbeResult& network,
                                                 const AppConfig& baseConfig);

private:
    static HostProbeResult probeHost(const AutoTuneInputs& inputs);
    static ClientProbeResult probeClient(const AutoTuneInputs& inputs);
    static NetworkProbeResult probeNetwork(const AutoTuneInputs& inputs);
};

} // namespace xcited
