#include "core/types.h"
#include "core/logger.h"
#include "core/config.h"
#include "core/auto_tuner.h"
#include "core/auto_updater.h"
#include "auth/xbox_auth.h"
#include "protocol/gssv_client.h"
#include "webrtc/stream_session.h"
#include "ui/ui_manager.h"
#include "platform/linux/vaapi_decoder.h"
#include "platform/linux/gl_renderer.h"
#include "platform/linux/sdl_audio_engine.h"
#include "platform/linux/sdl_input_manager.h"

#include <SDL2/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl2.h>

#ifdef __APPLE__
#include <pthread.h>
#elif defined(__linux__)
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace xcited {

namespace {

std::atomic<bool> g_signalStopRequested{false};

void handlePosixSignal(int /*sig*/) {
    g_signalStopRequested.store(true);
}

void boostCurrentThreadPriority(const char* threadName) {
#ifdef __APPLE__
    if (threadName && *threadName) {
        pthread_setname_np(threadName);
    }
    // Schedule latency-critical decode/render threads on Apple Silicon Performance cores
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
    if (threadName && *threadName) {
        pthread_setname_np(pthread_self(), threadName);
    }
    // Best-effort nice boost (succeeds under SteamOS/GameMode RLIMIT_NICE, silently ignored otherwise)
    const long tid = ::syscall(SYS_gettid);
    if (tid > 0) {
        (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(tid), -4);
    }
#else
    (void)threadName;
#endif
}

double monotonicNowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint32_t monotonicNowMs32() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return static_cast<uint32_t>(static_cast<uint64_t>(ms) & 0xFFFFFFFFull);
}

bool isEnvNonEmptyAndNotZero(const char* name) {
    const char* val = std::getenv(name);
    if (!val || !*val) {
        return false;
    }
    return std::string(val) != "0";
}

bool isSteamDeckGameMode() {
    return isEnvNonEmptyAndNotZero("GAMESCOPE_WAYLAND_DISPLAY") ||
           isEnvNonEmptyAndNotZero("SteamGamepadUI");
}

std::string generateScreenshotPath(const std::string& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    localtime_r(&now, &tmBuf);

    std::ostringstream oss;
    oss << "XcitedShot_"
        << std::put_time(&tmBuf, "%Y%m%d_%H%M%S")
        << ".png";
    return (std::filesystem::path(dir) / oss.str()).string();
}

struct LinuxAppContext {
    AppConfig config;
    CliOptions cli;

    GlRenderer renderer;
    VaapiH264Decoder decoder;
    SdlAudioEngine audio;
    SdlInputManager input;
    std::unique_ptr<XboxAuth> auth;
    GssvClient gssv;
    StreamSession session;
    UiManager ui;

    UiViewState viewState;
    UiCallbacks callbacks;

    bool running = true;
    std::atomic<bool> shuttingDown{false};

    // Thread synchronization
    std::mutex decoderMutex;
    std::mutex authOpMutex;
    std::mutex asyncMutex;

    // Pending async updates drained by UI/GL main thread every frame
    bool hasPendingAuth = false;
    AuthState pendingAuth;
    bool hasPendingAuthStatus = false;
    std::string pendingAuthStatus;
    bool hasPendingDeviceCode = false;
    bool pendingDeviceCodeActive = false;
    DeviceCodeInfo pendingDeviceCode;

    bool hasPendingConsoles = false;
    std::vector<ConsoleInfo> pendingConsoles;

    bool hasPendingSessionState = false;
    SessionState pendingSessionState = SessionState::Disconnected;
    std::string pendingSessionStatus;

    bool hasPendingToast = false;
    std::string pendingToast;

    bool hasPendingAutoTune = false;
    bool pendingAutoTuneAutoApply = false;
    AutoTuneReport pendingAutoTune;

    bool hasPendingUpdateStatus = false;
    UpdateStatus pendingUpdateStatus;

    std::vector<HotkeyAction> pendingHotkeys;

    bool triggerAutoRefreshAfterAuth = false;
    bool cliAutoConnectPending = false;

    // Auto-updater state
    std::atomic<bool> updateWorkerRunning{false};
    std::atomic<bool> updateCancelRequested{false};
    std::atomic<bool> restartAfterShutdown{false};
    std::atomic<bool> sessionActiveForUpdater{false};
    std::string stagedUpdatePath;
    UpdateInfo stagedUpdateInfo;
    double nextPeriodicUpdateCheckSec = 0.0;

    // Decode stats updated from videoDecodeThread
    std::mutex decodeStatsMutex;
    uint64_t decodedFrameCount = 0;
    double lastDecodeTimeMs = 0.0;
    uint32_t lastVideoWidth = 0;
    uint32_t lastVideoHeight = 0;
    bool lastHardwareDecode = false;

    // Active audio config tracking for live changes
    bool activeMicEnabled = false;
    SessionState appliedSessionState = SessionState::Disconnected;

    // Background worker threads
    std::thread authThread;
    std::thread consolesThread;
    std::thread autoTuneThread;
    std::thread updateThread;

    // Dedicated video decode queue & thread (bounded 3-frame drop-oldest, decoupled from WebRTC receive thread)
    std::mutex videoQueueMutex;
    std::condition_variable videoQueueCv;
    std::deque<AssembledVideoFrame> videoQueue;
    std::atomic<bool> videoThreadRunning{false};
    std::thread videoDecodeThread;

    void startVideoDecodeThread() {
        if (videoDecodeThread.joinable()) {
            return;
        }
        videoThreadRunning.store(true);
        videoDecodeThread = std::thread([this]() {
            boostCurrentThreadPriority("xcited-vdec");
            while (videoThreadRunning.load()) {
                AssembledVideoFrame frame;
                {
                    std::unique_lock<std::mutex> lock(videoQueueMutex);
                    videoQueueCv.wait(lock, [this]() {
                        return !videoThreadRunning.load() || !videoQueue.empty();
                    });
                    if (!videoThreadRunning.load()) {
                        break;
                    }
                    frame = std::move(videoQueue.front());
                    videoQueue.pop_front();
                }

                if (frame.annexBData.empty()) {
                    continue;
                }

                const uint32_t submittedMs = monotonicNowMs32();
                const uint64_t ts100ns = static_cast<uint64_t>(frame.rtpTimestamp) * 10000000ull / 90000ull;

                // Acquire a pooled YUV buffer from GlRenderer to eliminate 186-330 MB/s per-frame malloc/free churn
                LinuxDecodedFrame decoded = renderer.acquireFrameBuffer();
                bool gotFrame = false;
                {
                    std::lock_guard<std::mutex> lock(decoderMutex);
                    gotFrame = decoder.decode(frame.annexBData.data(), frame.annexBData.size(), ts100ns, decoded);
                }
                const uint32_t decodedMs = monotonicNowMs32();

                if (gotFrame) {
                    const uint32_t w = decoded.width;
                    const uint32_t h = decoded.height;
                    const double decMs = decoded.decodeTimeMs;
                    const bool hwDec = decoded.hardwareDecoded;

                    renderer.submitDecodedFrame(std::move(decoded));
                    const uint32_t renderedMs = monotonicNowMs32();

                    {
                        std::lock_guard<std::mutex> lock(decodeStatsMutex);
                        decodedFrameCount++;
                        lastDecodeTimeMs = decMs;
                        lastVideoWidth = w;
                        lastVideoHeight = h;
                        lastHardwareDecode = hwDec;
                    }

                    VideoFrameMetadata meta{};
                    meta.serverDataKey = frame.rtpTimestamp;
                    meta.firstPacketArrivalMs = static_cast<uint32_t>(static_cast<uint64_t>(frame.firstPacketArrivalMs) & 0xFFFFFFFFull);
                    meta.submittedTimeMs = submittedMs;
                    meta.decodedTimeMs = decodedMs;
                    meta.renderedTimeMs = renderedMs;
                    session.queueVideoFrameMetadata(meta);
                } else {
                    renderer.recycleFrameBuffer(std::move(decoded));
                }
            }
        });
    }

    void stopVideoDecodeThread() {
        videoThreadRunning.store(false);
        videoQueueCv.notify_all();
        if (videoDecodeThread.joinable()) {
            videoDecodeThread.join();
        }
        std::lock_guard<std::mutex> lock(videoQueueMutex);
        videoQueue.clear();
    }

    void postToast(const std::string& msg) {
        std::lock_guard<std::mutex> lock(asyncMutex);
        pendingToast = msg;
        hasPendingToast = true;
    }

    void postHotkey(HotkeyAction action) {
        if (action == HotkeyAction::None) {
            return;
        }
        std::lock_guard<std::mutex> lock(asyncMutex);
        pendingHotkeys.push_back(action);
    }

    void showToastOnUiThread(const std::string& msg, double durationSec = 3.2) {
        viewState.toastMessage = msg;
        viewState.toastExpireTimeSec = monotonicNowSec() + durationSec;
    }

    void startAudioIfStreaming() {
        audio.startPlayback(config.audio);
        if (config.audio.micEnabled) {
            audio.startMicrophone(config.audio, [this](const uint8_t* data, size_t size, uint32_t tsDelta) {
                session.pushMicrophoneOpusFrame(data, size, tsDelta);
            });
            activeMicEnabled = true;
        } else {
            audio.stopMicrophone();
            activeMicEnabled = false;
        }
    }

    void stopStreamMedia() {
        audio.stopMicrophone();
        audio.stopPlayback();
        activeMicEnabled = false;
        {
            std::lock_guard<std::mutex> lock(videoQueueMutex);
            videoQueue.clear();
        }
        {
            std::lock_guard<std::mutex> lock(decoderMutex);
            decoder.flush();
        }
        renderer.clearFrame();
    }

    void takeScreenshot() {
        const std::string dir = config.capture.outputDir.empty()
                                    ? ConfigManager::getDefaultCaptureDir()
                                    : config.capture.outputDir;
        const std::string path = generateScreenshotPath(dir);
        if (renderer.saveScreenshotPng(path)) {
            showToastOnUiThread("Screenshot saved: " + std::filesystem::path(path).filename().string());
        } else {
            showToastOnUiThread("No video frame available for screenshot.");
        }
    }

    void executeHotkeyOnUiThread(HotkeyAction action) {
        switch (action) {
            case HotkeyAction::ToggleOverlay:
                if (viewState.sessionState == SessionState::Streaming) {
                    viewState.showInStreamDrawer = !viewState.showInStreamDrawer;
                }
                break;
            case HotkeyAction::TogglePerfHud:
                config.showPerfHud = !config.showPerfHud;
                ConfigManager::save(config);
                showToastOnUiThread(config.showPerfHud ? "Performance HUD enabled" : "Performance HUD hidden");
                break;
            case HotkeyAction::ToggleFullscreen:
                renderer.toggleFullscreen();
                break;
            case HotkeyAction::Screenshot:
                takeScreenshot();
                break;
            case HotkeyAction::ToggleRecord:
                showToastOnUiThread("Clip recording uses SteamOS Game Recording.");
                break;
            case HotkeyAction::XboxGuide:
                if (viewState.sessionState == SessionState::Streaming) {
                    session.sendGuideButtonPulse();
                    showToastOnUiThread("Sent Xbox Guide button");
                }
                break;
            case HotkeyAction::ToggleMicMute:
                config.audio.micMuted = !config.audio.micMuted;
                audio.updateSettings(config.audio);
                ConfigManager::save(config);
                showToastOnUiThread(config.audio.micMuted ? "Microphone muted" : "Microphone unmuted");
                break;
            case HotkeyAction::QuickDisconnect:
                if (viewState.sessionState != SessionState::Disconnected) {
                    session.disconnect();
                    showToastOnUiThread("Disconnected from stream");
                }
                break;
            case HotkeyAction::RequestKeyframe:
                if (viewState.sessionState == SessionState::Streaming) {
                    session.requestKeyframe(true);
                    showToastOnUiThread("Keyframe requested");
                }
                break;
            default:
                break;
        }
    }

    void startRefreshConsolesAsync() {
        if (consolesThread.joinable()) {
            consolesThread.join();
        }
        viewState.loadingConsoles = true;
        const StreamingToken xHomeTok = viewState.auth.xHomeToken;
        const VideoSettings vidCfg = config.video;

        consolesThread = std::thread([this, xHomeTok, vidCfg]() {
            std::vector<ConsoleInfo> list;
            std::string err;
            if (!xHomeTok.valid()) {
                std::lock_guard<std::mutex> lock(authOpMutex);
                if (auth && auth->refreshStreamingTokens(err)) {
                    std::lock_guard<std::mutex> al(asyncMutex);
                    pendingAuth = auth->state();
                    hasPendingAuth = true;
                }
            }
            StreamingToken activeTok = xHomeTok;
            {
                std::lock_guard<std::mutex> lock(authOpMutex);
                if (auth) {
                    activeTok = auth->state().xHomeToken;
                }
            }
            if (activeTok.valid()) {
                if (!gssv.listConsoles(activeTok, vidCfg, list, err)) {
                    // Cached xHomeToken may have been invalidated server-side; force-refresh once and retry
                    std::string refreshErr;
                    bool refreshed = false;
                    {
                        std::lock_guard<std::mutex> lock(authOpMutex);
                        if (auth && auth->refreshStreamingTokens(refreshErr)) {
                            activeTok = auth->state().xHomeToken;
                            refreshed = activeTok.valid();
                            std::lock_guard<std::mutex> al(asyncMutex);
                            pendingAuth = auth->state();
                            hasPendingAuth = true;
                        }
                    }
                    if (!refreshed || !gssv.listConsoles(activeTok, vidCfg, list, err)) {
                        LOG_WARN("App", "Failed to list consoles: " + err);
                        postToast("Console refresh failed: " + err);
                    }
                }
            }
            std::lock_guard<std::mutex> lock(asyncMutex);
            pendingConsoles = std::move(list);
            hasPendingConsoles = true;
        });
    }

    void startAutoTuneAsync(bool autoApply) {
        if (autoTuneThread.joinable()) {
            autoTuneThread.join();
        }
        viewState.autoTuneRunning = true;
        viewState.showAutoTuneCard = true;

        AutoTuneInputs inputs{};
        inputs.gpuAdapterName = renderer.adapterName();
        inputs.hardwareDecodeActive = decoder.isHardwareAccelerated();
        inputs.tearingSupported = renderer.tearingSupported();
        inputs.hasGameInput = input.hasTriggerRumble();
        inputs.connectedGamepads = input.connectedGamepadCount();
        inputs.displayWidth = renderer.displayWidth();
        inputs.displayHeight = renderer.displayHeight();
        inputs.displayRefreshHz = renderer.displayRefreshHz();
        inputs.gssvBaseUri = viewState.auth.xHomeToken.baseUri;

        if (!viewState.consoles.empty()) {
            const ConsoleInfo* target = &viewState.consoles.front();
            for (const auto& c : viewState.consoles) {
                if (!config.lastConsoleId.empty() && c.serverId == config.lastConsoleId) {
                    target = &c;
                    break;
                }
            }
            inputs.hasConsole = true;
            inputs.targetConsole = *target;
        }
        if (viewState.stats.framesDecoded > 0) {
            inputs.hasWebRtcStats = true;
            inputs.recentStats = viewState.stats;
        }

        const AppConfig baseCfg = config;
        autoTuneThread = std::thread([this, inputs, baseCfg, autoApply]() {
            AutoTuneReport rep = AutoTuner::runFullSuite(inputs, baseCfg);
            std::lock_guard<std::mutex> lock(asyncMutex);
            pendingAutoTune = std::move(rep);
            pendingAutoTuneAutoApply = autoApply;
            hasPendingAutoTune = true;
        });
    }

    void applyAutoTuneReport() {
        if (!viewState.autoTuneReport.completed) {
            return;
        }
        config = viewState.autoTuneReport.recommendedConfig;
        if (callbacks.onConfigChanged) {
            callbacks.onConfigChanged();
        }
        showToastOnUiThread("Applied optimal settings (" + viewState.autoTuneReport.summaryTier + ")");
    }

    void startSilentSignInAsync() {
        if (authThread.joinable()) {
            authThread.join();
        }
        viewState.authStatusText = "Checking saved Xbox credentials...";
        authThread = std::thread([this]() {
            std::string err;
            bool ok = false;
            AuthState snapshot;
            {
                std::lock_guard<std::mutex> lock(authOpMutex);
                if (auth && auth->hasSavedCredentials()) {
                    ok = auth->trySilentSignIn(err);
                }
                if (auth) {
                    snapshot = auth->state();
                }
            }
            std::lock_guard<std::mutex> lock(asyncMutex);
            pendingAuth = snapshot;
            hasPendingAuth = true;
            pendingAuthStatus = ok ? ("Signed in as " + snapshot.gamertag) : "";
            hasPendingAuthStatus = true;
            if (ok) {
                triggerAutoRefreshAfterAuth = true;
            }
        });
    }

    void startDeviceCodeSignInAsync() {
        if (authThread.joinable()) {
            authThread.join();
        }
        viewState.authStatusText = "Requesting Microsoft device code...";
        authThread = std::thread([this]() {
            DeviceCodeInfo dcInfo;
            std::string err;
            bool started = false;
            {
                std::lock_guard<std::mutex> lock(authOpMutex);
                if (auth) {
                    started = auth->startDeviceCodeFlow(dcInfo, err);
                }
            }
            if (!started) {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingAuthStatus = "Sign-in failed: " + err;
                hasPendingAuthStatus = true;
                pendingDeviceCodeActive = false;
                hasPendingDeviceCode = true;
                return;
            }

            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingDeviceCode = dcInfo;
                pendingDeviceCodeActive = true;
                hasPendingDeviceCode = true;
                pendingAuthStatus = "Waiting for sign-in confirmation in your browser...";
                hasPendingAuthStatus = true;
            }

            const int pollIntervalMs = std::max(2, dcInfo.intervalSec) * 1000;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(dcInfo.expiresIn);

            while (!shuttingDown.load() && std::chrono::steady_clock::now() < deadline) {
                for (int waited = 0; waited < pollIntervalMs && !shuttingDown.load(); waited += 200) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (shuttingDown.load()) {
                    break;
                }

                int res = 0;
                AuthState snapshot;
                {
                    std::lock_guard<std::mutex> lock(authOpMutex);
                    if (auth) {
                        res = auth->pollDeviceCodeOnce(dcInfo.deviceCode, err);
                        snapshot = auth->state();
                    } else {
                        res = -1;
                    }
                }

                if (res == 1) {
                    std::lock_guard<std::mutex> lock(asyncMutex);
                    pendingAuth = snapshot;
                    hasPendingAuth = true;
                    pendingDeviceCodeActive = false;
                    hasPendingDeviceCode = true;
                    pendingAuthStatus = "Signed in as " + snapshot.gamertag;
                    hasPendingAuthStatus = true;
                    triggerAutoRefreshAfterAuth = true;
                    pendingToast = "Welcome, " + snapshot.gamertag + "!";
                    hasPendingToast = true;
                    return;
                }
                if (res < 0) {
                    std::lock_guard<std::mutex> lock(asyncMutex);
                    pendingDeviceCodeActive = false;
                    hasPendingDeviceCode = true;
                    pendingAuthStatus = "Sign-in failed: " + err;
                    hasPendingAuthStatus = true;
                    return;
                }
            }

            if (!shuttingDown.load()) {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingDeviceCodeActive = false;
                hasPendingDeviceCode = true;
                pendingAuthStatus = "Device code expired. Please try again.";
                hasPendingAuthStatus = true;
            }
        });
    }

    void postUpdateStatus(const UpdateStatus& st) {
        std::lock_guard<std::mutex> lock(asyncMutex);
        pendingUpdateStatus = st;
        hasPendingUpdateStatus = true;
    }

    void runDownloadAndApplyOnWorker(const UpdateInfo& info, const std::string& token, bool allowImmediateRestart) {
        UpdateStatus st;
        st.available = info;
        st.phase = UpdatePhase::Downloading;
        st.totalBytes = info.assetSizeBytes;
        st.statusText = "Downloading update (" + info.shortCommit + ")...";
        postUpdateStatus(st);

        std::string stagedPath;
        std::string err;
        bool cancelled = false;
        double lastUiPost = 0.0;

        const bool ok = AutoUpdater::downloadAndStage(
            info, token, stagedPath, err, cancelled,
            [this, &st, &lastUiPost](uint64_t dl, uint64_t tot) -> bool {
                if (shuttingDown.load() || updateCancelRequested.load()) return false;
                const double now = monotonicNowSec();
                if (now - lastUiPost >= 0.12 || (tot > 0 && dl >= tot)) {
                    lastUiPost = now;
                    st.downloadedBytes = dl;
                    st.totalBytes = tot > 0 ? tot : st.available.assetSizeBytes;
                    if (st.totalBytes > 0) {
                        const int pct = static_cast<int>((st.downloadedBytes * 100ull) / st.totalBytes);
                        st.statusText = "Downloading update (" + st.available.shortCommit + ")... " + std::to_string(pct) + "%";
                    }
                    postUpdateStatus(st);
                }
                return true;
            });

        if (cancelled || shuttingDown.load()) {
            st.phase = UpdatePhase::Available;
            st.statusText = "Update download cancelled.";
            postUpdateStatus(st);
            return;
        }
        if (!ok) {
            LOG_WARN("Updater", err);
            st.phase = UpdatePhase::Error;
            st.errorText = err;
            postUpdateStatus(st);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            stagedUpdatePath = stagedPath;
            stagedUpdateInfo = info;
        }

        // Never interrupt an active Xbox stream — hold ready until user finishes or clicks Restart Now
        if (!allowImmediateRestart || sessionActiveForUpdater.load()) {
            st.phase = UpdatePhase::ReadyToRestart;
            st.statusText = "Update " + info.shortCommit + " verified & ready.";
            postUpdateStatus(st);
            postToast("XcitedStream update (" + info.shortCommit + ") ready to restart.");
            return;
        }

        st.phase = UpdatePhase::Applying;
        st.statusText = "Installing update (" + info.shortCommit + ") and restarting...";
        postUpdateStatus(st);

        if (!AutoUpdater::applyStagedUpdate(stagedPath, info, err)) {
            LOG_ERROR("Updater", err);
            st.phase = UpdatePhase::Error;
            st.errorText = err;
            postUpdateStatus(st);
            return;
        }

        restartAfterShutdown.store(true);
    }

    void startUpdateCheckAsync(bool allowAutoInstall, bool manualTrigger, int initialDelayMs = 0) {
        if (updateWorkerRunning.exchange(true)) {
            return;
        }
        if (updateThread.joinable()) {
            updateThread.join();
        }
        updateCancelRequested.store(false);

        const std::string repo = config.updates.repo.empty() ? AutoUpdater::defaultRepo() : config.updates.repo;
        const bool autoInstall = allowAutoInstall && config.updates.autoInstall;

        UpdateStatus checking;
        checking.phase = UpdatePhase::Checking;
        checking.statusText = "Checking GitHub for updates...";
        postUpdateStatus(checking);

        updateThread = std::thread([this, repo, autoInstall, manualTrigger, initialDelayMs]() {
            for (int waited = 0; waited < initialDelayMs && !shuttingDown.load(); waited += 100) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (shuttingDown.load()) {
                updateWorkerRunning.store(false);
                return;
            }

            const std::string token = AutoUpdater::resolveEffectiveToken();
            const UpdateCheckResult res = AutoUpdater::checkForUpdates(repo, token);
            if (shuttingDown.load()) {
                updateWorkerRunning.store(false);
                return;
            }

            if (!res.ok) {
                LOG_WARN("Updater", "Update check failed: " + res.error);
                UpdateStatus st;
                st.phase = manualTrigger ? UpdatePhase::Error : UpdatePhase::Idle;
                st.errorText = res.error;
                postUpdateStatus(st);
                updateWorkerRunning.store(false);
                return;
            }

            if (!res.updateAvailable) {
                UpdateStatus st;
                st.phase = UpdatePhase::UpToDate;
                st.available = res.info;
                st.statusText = "Up to date (v" + AutoUpdater::currentVersion() + " · " + AutoUpdater::currentCommit() + ")";
                postUpdateStatus(st);
                if (manualTrigger) {
                    postToast("XcitedStream is up to date (" + AutoUpdater::currentCommit() + ").");
                }
                updateWorkerRunning.store(false);
                return;
            }

            LOG_INFO("Updater", "New GitHub build detected: " + res.info.shortCommit +
                                    " (current: " + AutoUpdater::currentCommit() + ")");

            if (autoInstall && !sessionActiveForUpdater.load()) {
                runDownloadAndApplyOnWorker(res.info, token, true);
            } else {
                UpdateStatus st;
                st.phase = UpdatePhase::Available;
                st.available = res.info;
                st.statusText = "Update available (" + res.info.shortCommit + ")";
                postUpdateStatus(st);
                postToast("New XcitedStream build (" + res.info.shortCommit + ") available!");
            }
            updateWorkerRunning.store(false);
        });
    }

    void startUpdateInstallAsync() {
        if (updateWorkerRunning.exchange(true)) {
            return;
        }
        if (updateThread.joinable()) {
            updateThread.join();
        }
        updateCancelRequested.store(false);

        const UpdateInfo info = viewState.updateStatus.available;
        std::string preStagedPath;
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            if (!stagedUpdatePath.empty() && stagedUpdateInfo.shortCommit == info.shortCommit &&
                std::filesystem::exists(stagedUpdatePath)) {
                preStagedPath = stagedUpdatePath;
            }
        }

        updateThread = std::thread([this, info, preStagedPath]() {
            if (!preStagedPath.empty()) {
                UpdateStatus st;
                st.available = info;
                st.phase = UpdatePhase::Applying;
                st.statusText = "Installing update (" + info.shortCommit + ") and restarting...";
                postUpdateStatus(st);

                std::string err;
                if (AutoUpdater::applyStagedUpdate(preStagedPath, info, err)) {
                    restartAfterShutdown.store(true);
                } else {
                    LOG_ERROR("Updater", err);
                    st.phase = UpdatePhase::Error;
                    st.errorText = err;
                    postUpdateStatus(st);
                }
            } else {
                const std::string token = AutoUpdater::resolveEffectiveToken();
                runDownloadAndApplyOnWorker(info, token, true);
            }
            updateWorkerRunning.store(false);
        });
    }

    void connectConsole(const ConsoleInfo& c) {
        if (!auth) {
            return;
        }
        config.lastConsoleId = c.serverId;
        ConfigManager::save(config);
        session.connectAsync(StreamMode::RemotePlay, *auth, c.serverId, config);
        showToastOnUiThread("Connecting to " + c.deviceName + "...");
    }

    void drainAsyncUpdates() {
        bool doRefreshAfterAuth = false;
        bool consolesJustArrived = false;
        bool doApplyAutoTune = false;
        std::vector<HotkeyAction> actionsToRun;

        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            if (hasPendingAuth) {
                viewState.auth = pendingAuth;
                hasPendingAuth = false;
            }
            if (hasPendingAuthStatus) {
                viewState.authStatusText = pendingAuthStatus;
                hasPendingAuthStatus = false;
            }
            if (hasPendingDeviceCode) {
                viewState.deviceCodeActive = pendingDeviceCodeActive;
                if (pendingDeviceCodeActive) {
                    viewState.deviceCode = pendingDeviceCode;
                }
                hasPendingDeviceCode = false;
            }
            if (hasPendingConsoles) {
                viewState.consoles = std::move(pendingConsoles);
                viewState.loadingConsoles = false;
                hasPendingConsoles = false;
                consolesJustArrived = true;
            }
            if (hasPendingSessionState) {
                viewState.sessionState = pendingSessionState;
                viewState.sessionStatusText = pendingSessionStatus;
                hasPendingSessionState = false;
            }
            if (hasPendingToast) {
                showToastOnUiThread(pendingToast);
                hasPendingToast = false;
            }
            if (hasPendingAutoTune) {
                viewState.autoTuneReport = std::move(pendingAutoTune);
                viewState.autoTuneRunning = false;
                viewState.showAutoTuneCard = true;
                doApplyAutoTune = pendingAutoTuneAutoApply;
                hasPendingAutoTune = false;
            }
            if (hasPendingUpdateStatus) {
                const bool wasDismissed = viewState.updateStatus.dismissed &&
                                          viewState.updateStatus.available.shortCommit == pendingUpdateStatus.available.shortCommit &&
                                          pendingUpdateStatus.phase == UpdatePhase::Available;
                viewState.updateStatus = std::move(pendingUpdateStatus);
                viewState.updateStatus.dismissed = wasDismissed;
                hasPendingUpdateStatus = false;
            }
            if (triggerAutoRefreshAfterAuth) {
                triggerAutoRefreshAfterAuth = false;
                doRefreshAfterAuth = true;
            }
            if (!pendingHotkeys.empty()) {
                actionsToRun.swap(pendingHotkeys);
            }
        }

        const bool sessionBusy = (viewState.sessionState != SessionState::Disconnected &&
                                  viewState.sessionState != SessionState::Error);
        sessionActiveForUpdater.store(sessionBusy);
        if (restartAfterShutdown.load() && !sessionBusy) {
            running = false;
        }

        for (HotkeyAction act : actionsToRun) {
            executeHotkeyOnUiThread(act);
        }

        if (doApplyAutoTune) {
            applyAutoTuneReport();
            config.autoTuneHasRun = true;
            ConfigManager::save(config);
        }

        if (consolesJustArrived && config.autoTuneOnStartup && !config.autoTuneHasRun && !viewState.autoTuneRunning) {
            config.autoTuneHasRun = true;
            ConfigManager::save(config);
            startAutoTuneAsync(true);
        }

        if (doRefreshAfterAuth && viewState.auth.signedIn) {
            if (viewState.auth.hasXHome) {
                startRefreshConsolesAsync();
            }
        }

        if (consolesJustArrived && cliAutoConnectPending && auth && viewState.auth.signedIn) {
            if (!cli.connectConsoleId.empty() || cli.autoConnectLast) {
                cliAutoConnectPending = false;
                std::string targetId = cli.connectConsoleId;
                if (targetId.empty() || targetId == "auto") {
                    targetId = config.lastConsoleId;
                }
                const ConsoleInfo* match = nullptr;
                for (const auto& c : viewState.consoles) {
                    if (!targetId.empty() && c.serverId == targetId) {
                        match = &c;
                        break;
                    }
                }
                if (!match && !viewState.consoles.empty()) {
                    match = &viewState.consoles.front();
                }
                if (match) {
                    connectConsole(*match);
                }
            }
        }

        if (viewState.sessionState != appliedSessionState) {
            const SessionState prev = appliedSessionState;
            appliedSessionState = viewState.sessionState;

            if (appliedSessionState == SessionState::Streaming) {
                viewState.showInStreamDrawer = false;
                startAudioIfStreaming();
                showToastOnUiThread(isSteamDeckGameMode()
                                        ? "Stream connected. Press View+Menu for overlay."
                                        : "Stream connected. Press F8 or View+Menu for overlay.");
            } else if (prev == SessionState::Streaming &&
                       (appliedSessionState == SessionState::Disconnected ||
                        appliedSessionState == SessionState::Error)) {
                viewState.showInStreamDrawer = false;
                stopStreamMedia();
                // Cleanly close PeerConnection & release GSSV session immediately on console-initiated disconnect
                session.disconnect();
                if (!viewState.sessionStatusText.empty() && viewState.sessionStatusText != "Disconnected") {
                    showToastOnUiThread(viewState.sessionStatusText, 6.0);
                }
            }
        }
    }
};

} // namespace

} // namespace xcited

int main(int argc, char** argv) {
    using namespace xcited;

    std::signal(SIGINT, handlePosixSignal);
    std::signal(SIGTERM, handlePosixSignal);

    const std::string appDir = ConfigManager::getAppDataDir();
    std::error_code ec;
    std::filesystem::create_directories(appDir, ec);
    Logger::instance().init(appDir + "/xcitedstream.log");
    LOG_INFO("App", "XcitedStream Linux/SteamOS v" + AutoUpdater::currentVersion() + " (" + AutoUpdater::currentCommit() + ") starting up...");
    AutoUpdater::cleanupPreviousUpdate();

    auto app = std::make_unique<LinuxAppContext>();
    app->config = ConfigManager::load();
    app->cli = ConfigManager::parseCommandLine(argc, argv);
    app->cliAutoConnectPending =
        !app->cli.connectConsoleId.empty() || !app->cli.launchCloudTitleId.empty() || app->cli.autoConnectLast;

    const bool gameMode = isSteamDeckGameMode();
    const bool startFullscreen = gameMode || app->cli.fullscreen || app->config.startFullscreen;
#if defined(__aarch64__) || defined(__arm64__)
    const uint32_t initW = gameMode ? 1920u : 1440u;
    const uint32_t initH = gameMode ? 1080u : 860u;
#else
    const uint32_t initW = gameMode ? 1280u : 1440u;
    const uint32_t initH = gameMode ? 800u : 860u;
#endif

    if (gameMode) {
        LOG_INFO("App", "SteamOS Game Mode / Gamescope detected — launching fullscreen.");
    }

    if (!app->renderer.init(initW, initH, startFullscreen, "XcitedStream")) {
        LOG_ERROR("App", "Failed to initialize SDL2 / OpenGL 3.3 Core renderer.");
        return -1;
    }

    if (!app->decoder.init(1920, 1080)) {
        LOG_WARN("App", "FFmpeg hardware H.264 decoder init warning: " + app->decoder.lastError());
    }

    // Initialize SDL GameController subsystem BEFORE ImGui_ImplSDL2 so gamepad nav detects
    // the Steam Virtual Gamepad immediately on frame 1.
    app->input.init();
    app->input.updateSettings(app->config.input, app->config.hotkeys);

    if (!app->ui.initLinux(app->renderer.window(), app->renderer.glContext())) {
        LOG_ERROR("App", "Failed to initialize ImGui Linux UI.");
    }

    app->auth = std::make_unique<XboxAuth>(appDir + "/tokens.vault");
    if (!app->config.forceRegionIp.empty()) {
        app->auth->setRegionIpOverride(app->config.forceRegionIp);
    }
    if (!app->config.preferredRegion.empty()) {
        app->auth->setPreferredRegion(app->config.preferredRegion);
    }

    app->viewState.gpuAdapterName = app->renderer.adapterName();
    app->viewState.hasImpulseTriggers = app->input.hasTriggerRumble();

    // Start dedicated H.264 decode thread before wiring WebRTC callbacks
    app->startVideoDecodeThread();

    // Wire StreamSession callbacks (bounded 3-frame drop-oldest queue identical to Windows)
    app->session.setVideoFrameCallback([ctx = app.get()](AssembledVideoFrame&& frame) {
        if (frame.annexBData.empty() || !ctx->videoThreadRunning.load()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(ctx->videoQueueMutex);
            if (frame.isKeyframe) {
                // Keyframe supersedes any older queued frames for instant low-latency recovery
                ctx->videoQueue.clear();
            } else if (ctx->videoQueue.size() >= 3) {
                // Keep queue bounded so decode latency never accumulates
                ctx->videoQueue.pop_front();
            }
            ctx->videoQueue.push_back(std::move(frame));
        }
        ctx->videoQueueCv.notify_one();
    });

    app->session.setAudioPacketCallback([ctx = app.get()](const uint8_t* opusData, size_t size, uint32_t) {
        ctx->audio.pushIncomingOpus(opusData, size);
    });

    app->session.setRumbleCallback([ctx = app.get()](const RumbleCommand& cmd) {
        ctx->input.applyRumble(cmd);
    });

    app->session.setGamepadPollCallback([ctx = app.get()]() {
        return ctx->input.pollGamepads();
    });

    app->session.setStateCallback([ctx = app.get()](SessionState s, const std::string& statusText) {
        std::lock_guard<std::mutex> lock(ctx->asyncMutex);
        ctx->pendingSessionState = s;
        ctx->pendingSessionStatus = statusText;
        ctx->hasPendingSessionState = true;
    });

    // Wire SdlInputManager callbacks (hotkeys queued onto main thread so chords from 125Hz thread stay GL/UI-safe)
    app->input.setMouseCallback([ctx = app.get()](const MouseInputEvent& ev) {
        ctx->session.queueMouseEvent(ev);
    });
    app->input.setKeyboardCallback([ctx = app.get()](const KeyboardInputEvent& ev) {
        ctx->session.queueKeyboardEvent(ev);
    });
    app->input.setHotkeyCallback([ctx = app.get()](HotkeyAction action) {
        ctx->postHotkey(action);
    });

    // Wire UI callbacks
    app->callbacks.onStartSignIn = [ctx = app.get()]() {
        ctx->startDeviceCodeSignInAsync();
    };
    app->callbacks.onSignOut = [ctx = app.get()]() {
        ctx->session.disconnect();
        {
            std::lock_guard<std::mutex> lock(ctx->authOpMutex);
            if (ctx->auth) {
                ctx->auth->signOut();
            }
        }
        ctx->viewState.auth = AuthState{};
        ctx->viewState.consoles.clear();
        ctx->viewState.deviceCodeActive = false;
        ctx->viewState.authStatusText = "Signed out.";
        ctx->showToastOnUiThread("Signed out of Xbox Network");
    };
    app->callbacks.onRefreshConsoles = [ctx = app.get()]() {
        ctx->startRefreshConsolesAsync();
    };
    app->callbacks.onConnectConsole = [ctx = app.get()](const ConsoleInfo& c) {
        ctx->connectConsole(c);
    };
    app->callbacks.onDisconnect = [ctx = app.get()]() {
        ctx->session.disconnect();
        ctx->viewState.sessionState = SessionState::Disconnected;
        ctx->viewState.sessionStatusText.clear();
    };
    app->callbacks.onConfigChanged = [ctx = app.get()]() {
        ConfigManager::save(ctx->config);
        ctx->input.updateSettings(ctx->config.input, ctx->config.hotkeys);
        ctx->audio.updateSettings(ctx->config.audio);

        if (ctx->viewState.sessionState == SessionState::Streaming) {
            ctx->session.updateVideoSettings(ctx->config.video);
            if (ctx->activeMicEnabled != ctx->config.audio.micEnabled) {
                if (ctx->config.audio.micEnabled) {
                    ctx->audio.startMicrophone(ctx->config.audio,
                                               [ctx](const uint8_t* data, size_t size, uint32_t tsDelta) {
                                                   ctx->session.pushMicrophoneOpusFrame(data, size, tsDelta);
                                               });
                } else {
                    ctx->audio.stopMicrophone();
                }
                ctx->activeMicEnabled = ctx->config.audio.micEnabled;
            }
        }
    };
    app->callbacks.onTakeScreenshot = [ctx = app.get()]() {
        ctx->takeScreenshot();
    };
    app->callbacks.onToggleRecording = [ctx = app.get()]() {
        ctx->showToastOnUiThread("Clip recording uses Steam Deck Game Recording on SteamOS.");
    };
    app->callbacks.onSendGuideButton = [ctx = app.get()]() {
        ctx->session.sendGuideButtonPulse();
    };
    app->callbacks.onRequestKeyframe = [ctx = app.get()]() {
        ctx->session.requestKeyframe(true);
        ctx->showToastOnUiThread("Keyframe requested");
    };
    app->callbacks.onToggleFullscreen = [ctx = app.get()]() {
        ctx->renderer.toggleFullscreen();
    };
    app->callbacks.onRunAutoTune = [ctx = app.get()](bool autoApply) {
        ctx->startAutoTuneAsync(autoApply);
    };
    app->callbacks.onApplyAutoTune = [ctx = app.get()]() {
        ctx->applyAutoTuneReport();
    };
    app->callbacks.onCheckUpdates = [ctx = app.get()]() {
        ctx->viewState.updateStatus.dismissed = false;
        ctx->startUpdateCheckAsync(false, true, 0);
    };
    app->callbacks.onInstallUpdate = [ctx = app.get()]() {
        ctx->startUpdateInstallAsync();
    };
    app->callbacks.onCancelUpdate = [ctx = app.get()]() {
        ctx->updateCancelRequested.store(true);
    };

    // Instant (<2ms) cached session restore so returning users land directly on the Consoles dashboard
    if (app->auth->restoreCachedSession()) {
        app->viewState.auth = app->auth->state();
        if (app->viewState.auth.xHomeToken.valid()) {
            app->viewState.authStatusText = "Signed in as " + app->viewState.auth.gamertag;
            app->startRefreshConsolesAsync();
        } else {
            app->startSilentSignInAsync();
        }
    } else {
        app->startSilentSignInAsync();
    }

    // Automatic GitHub update check on startup & every 15 minutes while idle
    app->nextPeriodicUpdateCheckSec = monotonicNowSec() + 900.0;
    if (app->config.updates.autoCheck) {
        app->startUpdateCheckAsync(true, false, 1500);
    }

    // Event-driven low-latency SDL2 / OpenGL 3.3 / ImGui render loop
    boostCurrentThreadPriority("xcited-main");
    auto fpsWindowStart = std::chrono::steady_clock::now();
    uint64_t fpsFramesAtStart = 0;
    double smoothedFps = 0.0;

    SDL_Event ev{};
    while (app->running && !g_signalStopRequested.load()) {
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                app->running = false;
                break;
            }
            if (app->renderer.newFrameEventType() != 0 && ev.type == app->renderer.newFrameEventType()) {
                app->renderer.acknowledgeFrameEvent();
                continue;
            }

            if (ev.type == SDL_WINDOWEVENT) {
                if (ev.window.event == SDL_WINDOWEVENT_CLOSE &&
                    app->renderer.window() &&
                    ev.window.windowID == SDL_GetWindowID(app->renderer.window())) {
                    app->running = false;
                    break;
                }
                if (ev.window.event == SDL_WINDOWEVENT_RESIZED ||
                    ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    app->renderer.resize(static_cast<uint32_t>(std::max(ev.window.data1, 1)),
                                         static_cast<uint32_t>(std::max(ev.window.data2, 1)));
                }
            }

            if (ImGui::GetCurrentContext() != nullptr) {
                ImGui_ImplSDL2_ProcessEvent(&ev);
            }

            const bool streamingNoOverlay =
                (app->viewState.sessionState == SessionState::Streaming && !app->viewState.showInStreamDrawer);

            if (streamingNoOverlay) {
                app->input.handleSdlEvent(ev);
            } else {
                if (ev.type == SDL_KEYDOWN && ev.key.repeat == 0 &&
                    ev.key.keysym.sym == SDLK_ESCAPE &&
                    app->viewState.sessionState == SessionState::Streaming &&
                    app->viewState.showInStreamDrawer) {
                    app->viewState.showInStreamDrawer = false;
                    continue;
                }

                const bool isControllerHotplug =
                    (ev.type == SDL_CONTROLLERDEVICEADDED || ev.type == SDL_CONTROLLERDEVICEREMOVED);
                const bool isKeyStateSync =
                    (ev.type == SDL_KEYUP ||
                     (ev.type == SDL_WINDOWEVENT && ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST));
                const bool isFnKey =
                    (ev.type == SDL_KEYDOWN &&
                     ev.key.keysym.sym >= SDLK_F1 && ev.key.keysym.sym <= SDLK_F12);

                if (isControllerHotplug || isKeyStateSync ||
                    (ev.type == SDL_KEYDOWN && (!app->ui.wantsKeyboard() || isFnKey))) {
                    app->input.handleSdlEvent(ev);
                }
            }
        }
        if (!app->running || g_signalStopRequested.load()) {
            break;
        }

        app->drainAsyncUpdates();
        if (!app->running || g_signalStopRequested.load()) {
            break;
        }

        const bool isStreaming = (app->viewState.sessionState == SessionState::Streaming);
        if (!isStreaming && app->config.updates.autoCheck && !app->updateWorkerRunning.load() &&
            monotonicNowSec() >= app->nextPeriodicUpdateCheckSec) {
            app->nextPeriodicUpdateCheckSec = monotonicNowSec() + 900.0;
            app->startUpdateCheckAsync(true, false, 0);
        }
        app->input.setStreamingActive(isStreaming, app->viewState.showInStreamDrawer);

        // Keep gamepad count & chords responsive on launcher screen too
        if (!isStreaming) {
            app->input.pollGamepads();
        } else {
            app->input.tickRumbleDecay();
        }
        app->viewState.connectedGamepads = app->input.connectedGamepadCount();
        app->viewState.hasImpulseTriggers = app->input.hasTriggerRumble();

        // Merge network & decode stats for HUD
        StreamStats stats = app->session.getNetworkStats();
        uint64_t curDecodedFrames = 0;
        {
            std::lock_guard<std::mutex> lock(app->decodeStatsMutex);
            curDecodedFrames = app->decodedFrameCount;
            stats.framesDecoded = curDecodedFrames;
            stats.decodeTimeMs = app->lastDecodeTimeMs;
            stats.videoWidth = app->lastVideoWidth;
            stats.videoHeight = app->lastVideoHeight;
            stats.hardwareDecodeActive = app->lastHardwareDecode;
            stats.hardwareDecoderName = app->decoder.shortBadgeName();
        }

        const auto nowTp = std::chrono::steady_clock::now();
        const double elapsedSec = std::chrono::duration<double>(nowTp - fpsWindowStart).count();
        if (elapsedSec >= 0.5) {
            const uint64_t deltaFrames = curDecodedFrames - fpsFramesAtStart;
            smoothedFps = static_cast<double>(deltaFrames) / elapsedSec;
            fpsFramesAtStart = curDecodedFrames;
            fpsWindowStart = nowTp;
        }
        stats.fps = smoothedFps;
        stats.rtxVsrActive = false;
        stats.tearingEnabled = app->renderer.tearingSupported() && app->config.video.allowTearing && !app->config.video.vsync;
        app->viewState.stats = stats;

        // Sleep lightly if minimized to avoid wasting battery/GPU on Steam Deck
        if (app->renderer.window() && (SDL_GetWindowFlags(app->renderer.window()) & SDL_WINDOW_MINIMIZED) != 0) {
            SDL_Delay(16);
            continue;
        }

        app->renderer.renderFrame(
            app->config.video,
            [ctx = app.get()]() {
                ctx->ui.render(ctx->config, ctx->viewState, ctx->callbacks);
            },
            app->viewState.stats);

        // Event-driven low-latency frame pacing:
        // Wakes in <0.1ms the instant VA-API submits a decoded frame OR SDL input arrives!
        if (!isStreaming || !app->config.video.vsync) {
            app->renderer.waitForFrameOrInput(app->ui.isAnimating() ? 8u : 16u);
        }
    }

    // Clean shutdown
    LOG_INFO("App", "XcitedStream Linux/SteamOS shutting down...");
    const bool relaunchUpdated = app->restartAfterShutdown.load();
    app->shuttingDown.store(true);
    app->updateCancelRequested.store(true);
    app->session.disconnect();
    app->stopVideoDecodeThread();
    app->stopStreamMedia();

    if (app->authThread.joinable()) app->authThread.join();
    if (app->consolesThread.joinable()) app->consolesThread.join();
    if (app->autoTuneThread.joinable()) app->autoTuneThread.join();
    if (app->updateThread.joinable()) app->updateThread.join();

    ConfigManager::save(app->config);
    app->input.shutdown();
    app->ui.shutdown();
    app->decoder.shutdown();
    app->renderer.shutdown();
    app.reset();

    SDL_Quit();

    if (relaunchUpdated) {
        AutoUpdater::relaunchLinux(argc, argv);
    }
    return 0;
}
