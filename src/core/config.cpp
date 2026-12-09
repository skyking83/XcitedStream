#include "core/config.h"
#include "core/logger.h"

#include <nlohmann/json.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#elif defined(__ANDROID__)
#include "platform/android/android_bridge.h"
#elif defined(__APPLE__)
#include <limits.h>
#include <mach-o/dyld.h>
#include <unistd.h>
#else
#include <limits.h>
#include <unistd.h>
#endif

namespace xcited {

using json = nlohmann::json;

namespace {
#ifdef _WIN32
std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::string getExecutableDir() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return ".";
    std::filesystem::path p(buf);
    return wideToUtf8(p.parent_path().wstring());
}
#elif defined(__APPLE__)
std::string getExecutableDir() {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size == 0) return ".";
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return ".";
    std::error_code ec;
    std::filesystem::path p = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
    if (ec) p = std::filesystem::path(buf.c_str());
    std::string parent = p.parent_path().string();
    return parent.empty() ? "." : parent;
}
#else
std::string getExecutableDir() {
    char buf[PATH_MAX]{};
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0 || n >= static_cast<ssize_t>(sizeof(buf) - 1)) {
        return ".";
    }
    buf[n] = '\0';
    std::filesystem::path p(buf);
    std::string parent = p.parent_path().string();
    return parent.empty() ? "." : parent;
}
#endif

bool ensureWritableDir(const std::string& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return false;
    const std::filesystem::path probe = std::filesystem::path(dir) / ".write_test";
    std::ofstream f(probe, std::ios::out | std::ios::trunc);
    if (!f.is_open()) return false;
    f.close();
    std::filesystem::remove(probe, ec);
    return true;
}
} // namespace

std::string ConfigManager::getAppDataDir() {
#ifdef _WIN32
    // Fully self-contained portable data folder right next to XcitedStream.exe
    std::string portableDir = getExecutableDir() + "\\data";
    if (ensureWritableDir(portableDir)) {
        return portableDir;
    }

    // Fallback to %APPDATA% only if the executable folder is read-only
    PWSTR path = nullptr;
    std::string result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path)) && path) {
        result = wideToUtf8(path) + "\\XcitedStream";
        CoTaskMemFree(path);
    } else {
        result = ".\\XcitedStreamData";
    }
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#elif defined(__ANDROID__)
    std::string result = androidGetFilesDir();
    if (result.empty()) {
        result = "./XcitedStreamData";
    }
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#elif defined(__APPLE__)
    const char* home = std::getenv("HOME");
    std::string result = (home && *home)
                             ? (std::string(home) + "/Library/Application Support/XcitedStream")
                             : "./XcitedStreamData";
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#else
    // Prefer portable data folder next to executable when writable (skip read-only AppImage mount)
    const char* appImage = std::getenv("APPIMAGE");
    if (!appImage || !*appImage) {
        std::string portableDir = getExecutableDir() + "/data";
        if (ensureWritableDir(portableDir)) {
            return portableDir;
        }
    }

    std::string result;
    const char* xdgConfig = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    if (xdgConfig && *xdgConfig) {
        result = std::string(xdgConfig) + "/XcitedStream";
    } else if (home && *home) {
        result = std::string(home) + "/.config/XcitedStream";
    } else {
        result = "./XcitedStreamData";
    }
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#endif
}

std::string ConfigManager::getDefaultCaptureDir() {
#ifdef _WIN32
    std::string portableCaptures = getExecutableDir() + "\\captures";
    if (ensureWritableDir(portableCaptures)) {
        return portableCaptures;
    }

    PWSTR path = nullptr;
    std::string result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &path)) && path) {
        result = wideToUtf8(path) + "\\XcitedStream";
        CoTaskMemFree(path);
    } else {
        result = getAppDataDir() + "\\captures";
    }
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#elif defined(__ANDROID__)
    std::string result = getAppDataDir() + "/captures";
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#elif defined(__APPLE__)
    const char* home = std::getenv("HOME");
    std::string result = (home && *home)
                             ? (std::string(home) + "/Movies/XcitedStream")
                             : (getAppDataDir() + "/captures");
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#else
    const char* appImage = std::getenv("APPIMAGE");
    if (!appImage || !*appImage) {
        std::string portableCaptures = getExecutableDir() + "/captures";
        if (ensureWritableDir(portableCaptures)) {
            return portableCaptures;
        }
    }

    std::string result;
    const char* home = std::getenv("HOME");
    if (home && *home) {
        result = std::string(home) + "/Videos/XcitedStream";
    } else {
        result = getAppDataDir() + "/captures";
    }
    std::error_code ec;
    std::filesystem::create_directories(result, ec);
    return result;
#endif
}

std::string ConfigManager::getConfigPath() {
#ifdef _WIN32
    return getAppDataDir() + "\\config.json";
#else
    return getAppDataDir() + "/config.json";
#endif
}

AppConfig ConfigManager::load(const std::string& path) {
    AppConfig cfg;
    cfg.capture.outputDir = getDefaultCaptureDir();

    std::ifstream f(path);
    if (!f.is_open()) {
        return cfg;
    }

    try {
        json j;
        f >> j;

        cfg.locale = j.value("locale", cfg.locale);
        cfg.preferredRegion = j.value("preferredRegion", cfg.preferredRegion);
        cfg.forceRegionIp = j.value("forceRegionIp", cfg.forceRegionIp);
        cfg.lastConsoleId = j.value("lastConsoleId", cfg.lastConsoleId);
        cfg.startFullscreen = j.value("startFullscreen", cfg.startFullscreen);
        cfg.minimizeToTray = j.value("minimizeToTray", cfg.minimizeToTray);
        cfg.showPerfHud = j.value("showPerfHud", cfg.showPerfHud);
        cfg.uiScaleMultiplier = std::clamp(j.value("uiScaleMultiplier", cfg.uiScaleMultiplier), 0.70f, 1.40f);
        cfg.autoTuneOnStartup = j.value("autoTuneOnStartup", cfg.autoTuneOnStartup);
        cfg.autoTuneHasRun = j.value("autoTuneHasRun", cfg.autoTuneHasRun);
        cfg.enableFoldableTabletop = j.value("enableFoldableTabletop", cfg.enableFoldableTabletop);
        cfg.tabletopPreferCompanionWithGamepad =
            j.value("tabletopPreferCompanionWithGamepad", cfg.tabletopPreferCompanionWithGamepad);

        if (j.contains("video")) {
            auto& v = j["video"];
            cfg.video.resolution = static_cast<ResolutionTier>(v.value("resolution", static_cast<int>(cfg.video.resolution)));
            cfg.video.codecProfile = static_cast<CodecProfilePreference>(v.value("codecProfile", static_cast<int>(cfg.video.codecProfile)));
            cfg.video.deviceProfile = static_cast<DeviceProfile>(v.value("deviceProfile", static_cast<int>(cfg.video.deviceProfile)));
            cfg.video.maxBitrateKbps = v.value("maxBitrateKbps", cfg.video.maxBitrateKbps);
            cfg.video.keyframeIntervalSec = v.value("keyframeIntervalSec", cfg.video.keyframeIntervalSec);
            cfg.video.upscaler = static_cast<UpscalerMode>(v.value("upscaler", static_cast<int>(cfg.video.upscaler)));
            cfg.video.casSharpness = v.value("casSharpness", cfg.video.casSharpness);
            cfg.video.vibrance = v.value("vibrance", cfg.video.vibrance);
            cfg.video.contrastBoost = v.value("contrastBoost", cfg.video.contrastBoost);
            cfg.video.theaterAmbientGlow = v.value("theaterAmbientGlow", cfg.video.theaterAmbientGlow);
            cfg.video.enableRtxVsr = v.value("enableRtxVsr", cfg.video.enableRtxVsr);
            cfg.video.rtxVsrQuality = v.value("rtxVsrQuality", cfg.video.rtxVsrQuality);
            cfg.video.aspectMode = static_cast<AspectRatioMode>(v.value("aspectMode", static_cast<int>(cfg.video.aspectMode)));
            cfg.video.customZoom = v.value("customZoom", cfg.video.customZoom);
            cfg.video.allowTearing = v.value("allowTearing", cfg.video.allowTearing);
            cfg.video.vsync = v.value("vsync", cfg.video.vsync);
            cfg.video.forceLowLatencyJitter = v.value("forceLowLatencyJitter", cfg.video.forceLowLatencyJitter);
            cfg.video.jitterBufferMaxFrames = v.value("jitterBufferMaxFrames", cfg.video.jitterBufferMaxFrames);
            cfg.video.enableRtcpNack = v.value("enableRtcpNack", cfg.video.enableRtcpNack);
        }

        if (j.contains("audio")) {
            auto& a = j["audio"];
            cfg.audio.enabled = a.value("enabled", cfg.audio.enabled);
            cfg.audio.volume = a.value("volume", cfg.audio.volume);
            cfg.audio.exclusiveMode = a.value("exclusiveMode", cfg.audio.exclusiveMode);
            cfg.audio.targetBitrateKbps = a.value("targetBitrateKbps", cfg.audio.targetBitrateKbps);
            cfg.audio.micEnabled = a.value("micEnabled", cfg.audio.micEnabled);
            cfg.audio.micMuted = a.value("micMuted", cfg.audio.micMuted);
            cfg.audio.micGain = a.value("micGain", cfg.audio.micGain);
            cfg.audio.outputDeviceId = a.value("outputDeviceId", cfg.audio.outputDeviceId);
            cfg.audio.inputDeviceId = a.value("inputDeviceId", cfg.audio.inputDeviceId);
        }

        if (j.contains("input")) {
            auto& in = j["input"];
            cfg.input.leftStickDeadzone = in.value("leftStickDeadzone", cfg.input.leftStickDeadzone);
            cfg.input.rightStickDeadzone = in.value("rightStickDeadzone", cfg.input.rightStickDeadzone);
            cfg.input.triggerDeadzone = in.value("triggerDeadzone", cfg.input.triggerDeadzone);
            cfg.input.enableRumble = in.value("enableRumble", cfg.input.enableRumble);
            cfg.input.enableImpulseTriggers = in.value("enableImpulseTriggers", cfg.input.enableImpulseTriggers);
            cfg.input.rumbleStrength = in.value("rumbleStrength", cfg.input.rumbleStrength);
            cfg.input.pollingRateHz = in.value("pollingRateHz", cfg.input.pollingRateHz);
            cfg.input.unorderedInput = in.value("unorderedInput", cfg.input.unorderedInput);
            cfg.input.enableKbmVirtualGamepad = in.value("enableKbmVirtualGamepad", cfg.input.enableKbmVirtualGamepad);
            cfg.input.enableNativeKbm = in.value("enableNativeKbm", cfg.input.enableNativeKbm);
            cfg.input.mouseSensitivity = in.value("mouseSensitivity", cfg.input.mouseSensitivity);
            cfg.input.touchControlsMode = static_cast<TouchControlsMode>(
                std::clamp(in.value("touchControlsMode", static_cast<int>(cfg.input.touchControlsMode)), 0, 2));
            cfg.input.touchControlsOpacity = std::clamp(in.value("touchControlsOpacity", cfg.input.touchControlsOpacity), 0.20f, 0.90f);
            cfg.input.touchControlsHaptics = in.value("touchControlsHaptics", cfg.input.touchControlsHaptics);
        }

        if (j.contains("hotkeys")) {
            auto& h = j["hotkeys"];
            cfg.hotkeys.toggleOverlayVk = h.value("toggleOverlayVk", cfg.hotkeys.toggleOverlayVk);
            cfg.hotkeys.togglePerfHudVk = h.value("togglePerfHudVk", cfg.hotkeys.togglePerfHudVk);
            cfg.hotkeys.toggleFullscreenVk = h.value("toggleFullscreenVk", cfg.hotkeys.toggleFullscreenVk);
            cfg.hotkeys.screenshotVk = h.value("screenshotVk", cfg.hotkeys.screenshotVk);
            cfg.hotkeys.toggleRecordVk = h.value("toggleRecordVk", cfg.hotkeys.toggleRecordVk);
            cfg.hotkeys.xboxGuideVk = h.value("xboxGuideVk", cfg.hotkeys.xboxGuideVk);
            cfg.hotkeys.toggleMicMuteVk = h.value("toggleMicMuteVk", cfg.hotkeys.toggleMicMuteVk);
            cfg.hotkeys.quickDisconnectVk = h.value("quickDisconnectVk", cfg.hotkeys.quickDisconnectVk);
        }

        if (j.contains("capture")) {
            auto& c = j["capture"];
            cfg.capture.outputDir = c.value("outputDir", cfg.capture.outputDir);
            cfg.capture.recordBitrateMbps = c.value("recordBitrateMbps", cfg.capture.recordBitrateMbps);
            cfg.capture.recordAudio = c.value("recordAudio", cfg.capture.recordAudio);
        }

        if (j.contains("updates")) {
            auto& u = j["updates"];
            cfg.updates.autoCheck = u.value("autoCheck", cfg.updates.autoCheck);
            cfg.updates.autoInstall = u.value("autoInstall", cfg.updates.autoInstall);
            cfg.updates.repo = u.value("repo", cfg.updates.repo);
        }
    } catch (const std::exception& ex) {
        LOG_WARN("Config", std::string("Failed parsing config.json, using defaults: ") + ex.what());
    }

    return cfg;
}

bool ConfigManager::save(const AppConfig& cfg, const std::string& path) {
    try {
        std::filesystem::path p(path);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path());
        }

        json j;
        j["locale"] = cfg.locale;
        j["preferredRegion"] = cfg.preferredRegion;
        j["forceRegionIp"] = cfg.forceRegionIp;
        j["lastConsoleId"] = cfg.lastConsoleId;
        j["startFullscreen"] = cfg.startFullscreen;
        j["minimizeToTray"] = cfg.minimizeToTray;
        j["showPerfHud"] = cfg.showPerfHud;
        j["uiScaleMultiplier"] = cfg.uiScaleMultiplier;
        j["autoTuneOnStartup"] = cfg.autoTuneOnStartup;
        j["autoTuneHasRun"] = cfg.autoTuneHasRun;
        j["enableFoldableTabletop"] = cfg.enableFoldableTabletop;
        j["tabletopPreferCompanionWithGamepad"] = cfg.tabletopPreferCompanionWithGamepad;

        j["video"] = {
            {"resolution", static_cast<int>(cfg.video.resolution)},
            {"codecProfile", static_cast<int>(cfg.video.codecProfile)},
            {"deviceProfile", static_cast<int>(cfg.video.deviceProfile)},
            {"maxBitrateKbps", cfg.video.maxBitrateKbps},
            {"keyframeIntervalSec", cfg.video.keyframeIntervalSec},
            {"upscaler", static_cast<int>(cfg.video.upscaler)},
            {"casSharpness", cfg.video.casSharpness},
            {"vibrance", cfg.video.vibrance},
            {"contrastBoost", cfg.video.contrastBoost},
            {"theaterAmbientGlow", cfg.video.theaterAmbientGlow},
            {"enableRtxVsr", cfg.video.enableRtxVsr},
            {"rtxVsrQuality", cfg.video.rtxVsrQuality},
            {"aspectMode", static_cast<int>(cfg.video.aspectMode)},
            {"customZoom", cfg.video.customZoom},
            {"allowTearing", cfg.video.allowTearing},
            {"vsync", cfg.video.vsync},
            {"forceLowLatencyJitter", cfg.video.forceLowLatencyJitter},
            {"jitterBufferMaxFrames", cfg.video.jitterBufferMaxFrames},
            {"enableRtcpNack", cfg.video.enableRtcpNack},
        };

        j["audio"] = {
            {"enabled", cfg.audio.enabled},
            {"volume", cfg.audio.volume},
            {"exclusiveMode", cfg.audio.exclusiveMode},
            {"targetBitrateKbps", cfg.audio.targetBitrateKbps},
            {"micEnabled", cfg.audio.micEnabled},
            {"micMuted", cfg.audio.micMuted},
            {"micGain", cfg.audio.micGain},
            {"outputDeviceId", cfg.audio.outputDeviceId},
            {"inputDeviceId", cfg.audio.inputDeviceId},
        };

        j["input"] = {
            {"leftStickDeadzone", cfg.input.leftStickDeadzone},
            {"rightStickDeadzone", cfg.input.rightStickDeadzone},
            {"triggerDeadzone", cfg.input.triggerDeadzone},
            {"enableRumble", cfg.input.enableRumble},
            {"enableImpulseTriggers", cfg.input.enableImpulseTriggers},
            {"rumbleStrength", cfg.input.rumbleStrength},
            {"pollingRateHz", cfg.input.pollingRateHz},
            {"unorderedInput", cfg.input.unorderedInput},
            {"enableKbmVirtualGamepad", cfg.input.enableKbmVirtualGamepad},
            {"enableNativeKbm", cfg.input.enableNativeKbm},
            {"mouseSensitivity", cfg.input.mouseSensitivity},
            {"touchControlsMode", static_cast<int>(cfg.input.touchControlsMode)},
            {"touchControlsOpacity", cfg.input.touchControlsOpacity},
            {"touchControlsHaptics", cfg.input.touchControlsHaptics},
        };

        j["hotkeys"] = {
            {"toggleOverlayVk", cfg.hotkeys.toggleOverlayVk},
            {"togglePerfHudVk", cfg.hotkeys.togglePerfHudVk},
            {"toggleFullscreenVk", cfg.hotkeys.toggleFullscreenVk},
            {"screenshotVk", cfg.hotkeys.screenshotVk},
            {"toggleRecordVk", cfg.hotkeys.toggleRecordVk},
            {"xboxGuideVk", cfg.hotkeys.xboxGuideVk},
            {"toggleMicMuteVk", cfg.hotkeys.toggleMicMuteVk},
            {"quickDisconnectVk", cfg.hotkeys.quickDisconnectVk},
        };

        j["capture"] = {
            {"outputDir", cfg.capture.outputDir},
            {"recordBitrateMbps", cfg.capture.recordBitrateMbps},
            {"recordAudio", cfg.capture.recordAudio},
        };

        j["updates"] = {
            {"autoCheck", cfg.updates.autoCheck},
            {"autoInstall", cfg.updates.autoInstall},
            {"repo", cfg.updates.repo},
        };

        std::ofstream f(path, std::ios::out | std::ios::trunc);
        f << j.dump(2);
        return f.good();
    } catch (const std::exception& ex) {
        LOG_ERROR("Config", std::string("Failed saving config.json: ") + ex.what());
        return false;
    }
}

CliOptions ConfigManager::parseCommandLine(int argc, char** argv) {
    CliOptions opts;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--connect-console" || arg == "-c") && i + 1 < argc) {
            opts.connectConsoleId = argv[++i];
        } else if (arg == "--connect-console") {
            opts.autoConnectLast = true;
        } else if (arg == "--auto-connect") {
            opts.autoConnectLast = true;
        } else if (arg == "--xcloud" && i + 1 < argc) {
            opts.launchCloudTitleId = argv[++i];
        } else if (arg == "--fullscreen" || arg == "-f") {
            opts.fullscreen = true;
        } else if (arg == "--minimized") {
            opts.minimized = true;
        }
    }
    return opts;
}

#ifdef _WIN32
CliOptions ConfigManager::parseCommandLineW(const wchar_t* cmdLine) {
    CliOptions opts;
    if (!cmdLine || !*cmdLine) return opts;
    int argc = 0;
    LPWSTR* argvW = CommandLineToArgvW(cmdLine, &argc);
    if (!argvW) return opts;

    std::vector<std::string> storage;
    std::vector<char*> argv;
    storage.reserve(argc);
    argv.reserve(argc);
    for (int i = 0; i < argc; ++i) {
        storage.push_back(wideToUtf8(argvW[i]));
        argv.push_back(storage.back().data());
    }
    LocalFree(argvW);
    return parseCommandLine(argc, argv.data());
}
#endif

} // namespace xcited
