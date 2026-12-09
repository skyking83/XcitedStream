#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <array>
#include <atomic>

namespace xcited {

enum class StreamMode {
    RemotePlay,   // xhome
    CloudGaming,  // xgpuweb / xgpuwebf2p
};

enum class ResolutionTier {
    Res720p,
    Res1080p,
    Res1080pHQ,
    Res1440p,
};

enum class CodecProfilePreference {
    H264High,       // profile-level-id=6400 / 4d
    H264Main,       // profile-level-id=4d
    H264Constrained // profile-level-id=42e
};

enum class DeviceProfile {
    WindowsDesktop, // 1440p / 1080p HQ desktop profile
    SamsungTV,      // High-bitrate TV profile spoofing
    XboxAppNative,  // Microsoft.GamingApp native profile
};

enum class UpscalerMode {
    Bilinear,
    Lanczos3,
    FidelityFXCAS,
    NvidiaRtxVSR,
};

enum class AspectRatioMode {
    Pillarbox16x9,  // Preserve exact 16:9 with black bars on 3440x1440
    StretchFill,    // Fill full 3440x1440
    ZoomCrop,       // Fill width, crop top/bottom
    CustomZoom,     // User-adjustable zoom factor
};

enum class TouchControlsMode {
    Auto = 0,       // Automatically show touch gamepad when no physical controller is connected
    AlwaysOn = 1,   // Always show touch gamepad while streaming
    Off = 2,        // Never show touch gamepad
};

enum class FoldPosture {
    Flat = 0,       // Normal phone / flat unfolded tablet
    Tabletop = 1,   // Half-folded horizontally (top half video, bottom half controls/deck)
    Book = 2,       // Half-folded vertically
};

struct FoldState {
    FoldPosture posture = FoldPosture::Flat;
    int hingeLeft = 0;
    int hingeTop = 0;
    int hingeRight = 0;
    int hingeBottom = 0;
    bool isSeparating = false;
};

struct VideoSettings {
    ResolutionTier resolution = ResolutionTier::Res1440p;
    CodecProfilePreference codecProfile = CodecProfilePreference::H264High;
    DeviceProfile deviceProfile = DeviceProfile::WindowsDesktop;
    uint32_t maxBitrateKbps = 30000; // 30 Mbps default unlocked ceiling
    uint32_t keyframeIntervalSec = 0; // 0 = on-demand PLI only

    UpscalerMode upscaler = UpscalerMode::FidelityFXCAS;
    float casSharpness = 0.65f;       // 0.0 - 1.0
    float vibrance = 0.0f;            // 0.0 - 0.50 smart non-clipping saturation lift (great for VR LCD panels)
    float contrastBoost = 0.0f;       // 0.0 - 0.25 gentle S-curve black-level/contrast punch
    bool theaterAmbientGlow = false;  // GPU Ambilight soft edge glow in letterbox/pillarbox margins
    bool enableRtxVsr = false;        // D3D11 VideoProcessor NVIDIA RTX VSR extension
    int rtxVsrQuality = 3;            // 1..4

    AspectRatioMode aspectMode = AspectRatioMode::Pillarbox16x9;
    float customZoom = 1.0f;          // 1.0 - 1.4
    bool allowTearing = true;         // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING / VRR
    bool vsync = false;               // false = lowest latency (Independent Flip)
    bool forceLowLatencyJitter = true; // 0-1 frame LAN jitter buffer
    int jitterBufferMaxFrames = 2;
    bool enableRtcpNack = true;        // RFC 4585 fast LAN packet recovery without IDR stalls
};

struct AudioSettings {
    bool enabled = true;
    float volume = 1.0f;              // 0.0 - 1.0
    bool exclusiveMode = false;       // WASAPI Exclusive vs Low-Latency Shared (IAudioClient3)
    uint32_t targetBitrateKbps = 128; // Opus stereo
    bool micEnabled = false;          // WASAPI mic capture -> Opus -> WebRTC
    bool micMuted = false;
    float micGain = 1.0f;
    std::string outputDeviceId;       // empty = Windows default
    std::string inputDeviceId;        // empty = Windows default
};

struct InputSettings {
    float leftStickDeadzone = 0.08f;
    float rightStickDeadzone = 0.08f;
    float triggerDeadzone = 0.02f;
    bool enableRumble = true;
    bool enableImpulseTriggers = true;
    float rumbleStrength = 1.0f;
    uint32_t pollingRateHz = 125;     // 125 Hz Xbox input cadence
    bool unorderedInput = true;       // Unordered SCTP input channel (zero head-of-line blocking)

    bool enableKbmVirtualGamepad = false;
    bool enableNativeKbm = true;      // For supported xCloud titles
    float mouseSensitivity = 1.0f;

    TouchControlsMode touchControlsMode = TouchControlsMode::Auto;
    float touchControlsOpacity = 0.60f; // 0.20 .. 0.90
    bool touchControlsHaptics = true;
};

struct HotkeySettings {
    uint32_t toggleOverlayVk = 0x77;    // F8 (or Ctrl+Shift+O)
    uint32_t togglePerfHudVk = 0x78;    // F9
    uint32_t toggleFullscreenVk = 0x7A; // F11
    uint32_t screenshotVk = 0x7B;       // F12
    uint32_t toggleRecordVk = 0x79;     // F10
    uint32_t xboxGuideVk = 0x24;        // Home
    uint32_t toggleMicMuteVk = 0x76;    // F7
    uint32_t quickDisconnectVk = 0x75;  // F6
};

struct CaptureSettings {
    std::string outputDir;            // Defaults to %USERPROFILE%\Videos\XcitedStream
    uint32_t recordBitrateMbps = 25;
    bool recordAudio = true;
};

struct UpdateSettings {
    bool autoCheck = true;            // Automatically check GitHub Releases on startup & every 15 min
    bool autoInstall = true;          // Automatically download, verify & relaunch when idle (never mid-stream)
    std::string repo = "skyking83/XcitedStream";
};

struct AppConfig {
    std::string locale = "en-US";
    std::string preferredRegion;      // Empty = default region
    std::string forceRegionIp;        // Optional X-Forwarded-For region override
    std::string lastConsoleId;
    bool startFullscreen = false;
    bool minimizeToTray = true;
    bool showPerfHud = true;
    float uiScaleMultiplier = 1.0f;   // Optional user UI zoom multiplier (0.70..1.40, used on Android/mobile)
    bool autoTuneOnStartup = true;    // Automatically run Auto-Tune once on first launch for optimal hardware defaults
    bool autoTuneHasRun = false;      // Recorded after initial Auto-Tune so subsequent manual tweaks are preserved
    bool enableFoldableTabletop = true; // Split video above hinge & deck/gamepad below hinge on half-folded devices
    bool tabletopPreferCompanionWithGamepad = true; // Show telemetry/quick deck below hinge when physical gamepad is paired

    VideoSettings video;
    AudioSettings audio;
    InputSettings input;
    HotkeySettings hotkeys;
    CaptureSettings capture;
    UpdateSettings updates;
};

struct CliOptions {
    std::string connectConsoleId;     // --connect-console <serverId|auto>
    std::string launchCloudTitleId;   // --xcloud <titleId>
    bool fullscreen = false;          // --fullscreen
    bool minimized = false;           // --minimized
    bool autoConnectLast = false;     // --auto-connect
};

struct ConsoleInfo {
    std::string deviceName;
    std::string serverId;
    std::string powerState;           // "On", "ConnectedStandby", "Off"
    std::string consoleType;          // "XboxSeriesX", "XboxSeriesS", "XboxOne"
    std::string playPath;
    bool outOfHomeWarning = false;
    bool wirelessWarning = false;
    bool isDevKit = false;
};

struct CloudTitleInfo {
    std::string titleId;
    std::string productId;
    std::string title;
    std::string publisher;
    bool supportsKbm = false;
};

struct StreamStats {
    double fps = 0.0;
    double bitrateMbps = 0.0;
    double decodeTimeMs = 0.0;
    double renderTimeMs = 0.0;
    double rttMs = 0.0;
    double jitterMs = 0.0;
    double packetLossPct = 0.0;
    uint32_t videoWidth = 0;
    uint32_t videoHeight = 0;
    uint64_t framesDecoded = 0;
    uint64_t framesDropped = 0;
    uint64_t keyframeRequests = 0;
    uint64_t nacksSent = 0;
    uint64_t packetsRecovered = 0;
    uint32_t rembMbps = 0;
    bool hardwareDecodeActive = false;
    bool rtxVsrActive = false;
    bool tearingEnabled = false;
    bool unorderedInputActive = false;
    std::string iceCandidateType;     // "host", "srflx", "relay"
    std::string codecName = "H.264";
    std::string hardwareDecoderName;  // e.g. "IRIS V4L2", "VA-API", "VTB", "NVDEC", "SW"
};

enum class SessionState {
    Disconnected,
    Authenticating,
    Provisioning,
    WaitingForConsoleAuth,
    NegotiatingWebRTC,
    ConnectingICE,
    Streaming,
    Error,
};

struct GamepadState {
    uint8_t index = 0;
    bool connected = false;
    bool nexus = false;
    bool menu = false;
    bool view = false;
    bool a = false;
    bool b = false;
    bool x = false;
    bool y = false;
    bool dpadUp = false;
    bool dpadDown = false;
    bool dpadLeft = false;
    bool dpadRight = false;
    bool leftShoulder = false;
    bool rightShoulder = false;
    bool leftThumb = false;
    bool rightThumb = false;

    float leftThumbX = 0.0f;   // -1.0 .. 1.0
    float leftThumbY = 0.0f;   // -1.0 .. 1.0 (+1 = up)
    float rightThumbX = 0.0f;  // -1.0 .. 1.0
    float rightThumbY = 0.0f;  // -1.0 .. 1.0 (+1 = up)
    float leftTrigger = 0.0f;  // 0.0 .. 1.0
    float rightTrigger = 0.0f; // 0.0 .. 1.0
};

struct RumbleCommand {
    uint8_t gamepadIndex = 0;
    float leftMotor = 0.0f;        // 0.0 .. 1.0
    float rightMotor = 0.0f;       // 0.0 .. 1.0
    float leftTrigger = 0.0f;      // 0.0 .. 1.0
    float rightTrigger = 0.0f;     // 0.0 .. 1.0
    uint16_t durationMs = 0;
    uint16_t delayMs = 0;
    uint8_t repeat = 0;
};

struct MouseInputEvent {
    int32_t x = 0;
    int32_t y = 0;
    int32_t wheelX = 0;
    int32_t wheelY = 0;
    uint8_t buttons = 0;
    uint8_t relative = 1; // 1 = relative delta, 0 = absolute
};

struct KeyboardInputEvent {
    bool pressed = false;
    uint8_t vkey = 0;
};

struct VideoFrameMetadata {
    uint32_t serverDataKey = 0;
    uint32_t firstPacketArrivalMs = 0;
    uint32_t submittedTimeMs = 0;
    uint32_t decodedTimeMs = 0;
    uint32_t renderedTimeMs = 0;
};

} // namespace xcited
