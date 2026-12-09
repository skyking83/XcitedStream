#include "core/types.h"
#include "core/logger.h"
#include "core/config.h"
#include "core/auto_tuner.h"
#include "core/auto_updater.h"
#include "auth/xbox_auth.h"
#include "protocol/gssv_client.h"
#include "webrtc/stream_session.h"
#include "video/mf_decoder.h"
#include "video/d3d11_renderer.h"
#include "audio/audio_engine.h"
#include "input/input_manager.h"
#include "capture/media_capture.h"
#include "ui/ui_manager.h"
#include "resource.h"

#include <windows.h>
#include <avrt.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <timeapi.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace xcited {

namespace {

constexpr UINT kWmTrayIcon = WM_APP + 10;
constexpr UINT kTrayIconId = 1;
constexpr UINT kCmdTrayShow = 1001;
constexpr UINT kCmdTrayConnectLast = 1002;
constexpr UINT kCmdTrayExit = 1003;
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaUseImmersiveDarkModeLegacy = 19;

double monotonicNowSec() {
    return static_cast<double>(GetTickCount64()) / 1000.0;
}

uint32_t monotonicNowMs32() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return static_cast<uint32_t>(static_cast<uint64_t>(ms) & 0xFFFFFFFFull);
}

struct AppContext {
    HWND hwnd = nullptr;
    AppConfig config;
    CliOptions cli;

    D3D11Renderer renderer;
    MfH264Decoder decoder;
    AudioEngine audio;
    InputManager input;
    MediaCapture capture;
    std::unique_ptr<XboxAuth> auth;
    GssvClient gssv;
    StreamSession session;
    UiManager ui;

    UiViewState viewState;
    UiCallbacks callbacks;

    // Fullscreen state
    bool isFullscreen = false;
    DWORD savedStyle = 0;
    WINDOWPLACEMENT savedPlacement{sizeof(WINDOWPLACEMENT)};

    // Tray state
    bool trayAdded = false;
    bool running = true;
    std::atomic<bool> shuttingDown{false};

    // Thread synchronization
    std::mutex decoderMutex;
    std::mutex authOpMutex;
    std::mutex asyncMutex;

    // Pending async updates drained by UI thread every frame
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

    // Decode stats updated from WebRTC thread
    std::mutex decodeStatsMutex;
    uint64_t decodedFrameCount = 0;
    uint64_t lastRecordedFrameCount = 0;
    double lastDecodeTimeMs = 0.0;
    uint32_t lastVideoWidth = 0;
    uint32_t lastVideoHeight = 0;
    bool lastHardwareDecode = false;

    // Active audio config tracking for live changes
    bool activeAudioExclusive = false;
    bool activeMicEnabled = false;
    SessionState appliedSessionState = SessionState::Disconnected;

    // Background worker threads
    std::thread authThread;
    std::thread consolesThread;
    std::thread autoTuneThread;
    std::thread updateThread;

    // Dedicated hardware video decode queue & thread (decoupled from libdatachannel receive thread)
    std::mutex videoQueueMutex;
    std::condition_variable videoQueueCv;
    std::deque<AssembledVideoFrame> videoQueue;
    std::atomic<bool> videoThreadRunning{false};
    std::thread videoDecodeThread;

    void startVideoDecodeThread() {
        if (videoDecodeThread.joinable()) return;
        videoThreadRunning.store(true);
        videoDecodeThread = std::thread([this]() {
            const HRESULT thrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            // Gentle above-normal priority without MMCSS "Games" so Windows NDIS NetworkThrottlingIndex
            // never throttles libdatachannel's 40 Mbps UDP/SRTP/SCTP receive thread.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

            while (videoThreadRunning.load()) {
                AssembledVideoFrame frame;
                {
                    std::unique_lock<std::mutex> lock(videoQueueMutex);
                    videoQueueCv.wait(lock, [this]() {
                        return !videoThreadRunning.load() || !videoQueue.empty();
                    });
                    if (!videoThreadRunning.load()) break;
                    frame = std::move(videoQueue.front());
                    videoQueue.pop_front();
                }

                if (frame.annexBData.empty()) continue;

                const uint32_t submittedMs = monotonicNowMs32();
                const uint64_t ts100ns = static_cast<uint64_t>(frame.rtpTimestamp) * 10000000ull / 90000ull;

                DecodedFrame decoded;
                bool gotFrame = false;
                {
                    std::lock_guard<std::mutex> lock(decoderMutex);
                    gotFrame = decoder.decode(frame.annexBData.data(), frame.annexBData.size(), ts100ns, decoded);
                }
                const uint32_t decodedMs = monotonicNowMs32();

                if (gotFrame) {
                    renderer.submitDecodedFrame(decoded);
                    const uint32_t renderedMs = monotonicNowMs32();

                    {
                        std::lock_guard<std::mutex> lock(decodeStatsMutex);
                        decodedFrameCount++;
                        lastDecodeTimeMs = decoded.decodeTimeMs;
                        lastVideoWidth = decoded.width;
                        lastVideoHeight = decoded.height;
                        lastHardwareDecode = decoded.hardwareDecoded;
                    }

                    VideoFrameMetadata meta{};
                    meta.serverDataKey = frame.rtpTimestamp;
                    meta.firstPacketArrivalMs = static_cast<uint32_t>(static_cast<uint64_t>(frame.firstPacketArrivalMs) & 0xFFFFFFFFull);
                    meta.submittedTimeMs = submittedMs;
                    meta.decodedTimeMs = decodedMs;
                    meta.renderedTimeMs = renderedMs;
                    session.queueVideoFrameMetadata(meta);
                }
            }

            if (SUCCEEDED(thrCom)) {
                CoUninitialize();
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

    void showToastOnUiThread(const std::string& msg, double durationSec = 3.2) {
        viewState.toastMessage = msg;
        viewState.toastExpireTimeSec = monotonicNowSec() + durationSec;
    }

    void toggleFullscreen() {
        if (!hwnd) return;
        if (!isFullscreen) {
            savedStyle = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
            savedPlacement.length = sizeof(WINDOWPLACEMENT);
            GetWindowPlacement(hwnd, &savedPlacement);

            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{sizeof(MONITORINFO)};
            if (GetMonitorInfoW(mon, &mi)) {
                SetWindowLongW(hwnd, GWL_STYLE, static_cast<LONG>(savedStyle & ~WS_OVERLAPPEDWINDOW));
                SetWindowPos(hwnd, HWND_TOP,
                             mi.rcMonitor.left, mi.rcMonitor.top,
                             mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top,
                             SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
                isFullscreen = true;
            }
        } else {
            SetWindowLongW(hwnd, GWL_STYLE, static_cast<LONG>(savedStyle));
            SetWindowPlacement(hwnd, &savedPlacement);
            SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            isFullscreen = false;
        }
    }

    void addTrayIcon() {
        if (!hwnd || trayAdded) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(NOTIFYICONDATAW);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = kWmTrayIcon;
        HICON trayIcon = static_cast<HICON>(LoadImageW(
            GetModuleHandleW(nullptr),
            MAKEINTRESOURCEW(IDI_APP_ICON),
            IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR));
        nid.hIcon = trayIcon ? trayIcon : LoadIconW(nullptr, IDI_APPLICATION);
        wcsncpy_s(nid.szTip, L"XcitedStream", _TRUNCATE);
        trayAdded = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
        if (trayIcon) {
            DestroyIcon(trayIcon);
        }
    }

    void removeTrayIcon() {
        if (!hwnd || !trayAdded) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(NOTIFYICONDATAW);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        trayAdded = false;
    }

    void restoreFromTray() {
        if (!hwnd) return;
        ShowWindow(hwnd, SW_SHOW);
        if (IsIconic(hwnd)) {
            ShowWindow(hwnd, SW_RESTORE);
        }
        SetForegroundWindow(hwnd);
    }

    void startAudioIfStreaming() {
        audio.startPlayback(config.audio);
        activeAudioExclusive = config.audio.exclusiveMode;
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
        if (capture.isRecording()) {
            const std::string savedPath = capture.stopRecording();
            if (!savedPath.empty()) {
                showToastOnUiThread("Recording saved: " + std::filesystem::path(savedPath).filename().string());
            }
        }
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
        std::vector<uint8_t> bgra;
        uint32_t w = 0, h = 0;
        if (!renderer.captureCurrentFrameBGRA(bgra, w, h) || bgra.empty()) {
            showToastOnUiThread("No video frame available for screenshot.");
            return;
        }
        const std::string dir = config.capture.outputDir.empty()
                                    ? ConfigManager::getDefaultCaptureDir()
                                    : config.capture.outputDir;
        const std::string path = MediaCapture::generateTimestampFilename(dir, "XcitedShot", "png");
        if (MediaCapture::savePngFromBGRA(path, bgra.data(), w, h)) {
            showToastOnUiThread("Screenshot saved: " + std::filesystem::path(path).filename().string());
        } else {
            showToastOnUiThread("Failed to save screenshot.");
        }
    }

    void toggleRecording() {
        if (capture.isRecording()) {
            const std::string path = capture.stopRecording();
            if (!path.empty()) {
                showToastOnUiThread("Recording saved: " + std::filesystem::path(path).filename().string());
            } else {
                showToastOnUiThread("Recording stopped.");
            }
            return;
        }

        uint32_t w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lock(decodeStatsMutex);
            w = lastVideoWidth;
            h = lastVideoHeight;
        }
        if (w == 0 || h == 0) {
            w = renderer.backbufferWidth();
            h = renderer.backbufferHeight();
        }
        const std::string dir = config.capture.outputDir.empty()
                                    ? ConfigManager::getDefaultCaptureDir()
                                    : config.capture.outputDir;
        const std::string path = MediaCapture::generateTimestampFilename(dir, "XcitedClip", "mp4");
        if (capture.startRecording(path, w, h, 60, config.capture.recordBitrateMbps, config.capture.recordAudio)) {
            showToastOnUiThread("Recording started: " + std::filesystem::path(path).filename().string());
        } else {
            showToastOnUiThread("Failed to start recording.");
        }
    }

    void startRefreshConsolesAsync() {
        if (consolesThread.joinable()) consolesThread.join();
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
                if (auth) activeTok = auth->state().xHomeToken;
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
        if (autoTuneThread.joinable()) autoTuneThread.join();
        viewState.autoTuneRunning = true;
        viewState.showAutoTuneCard = true;

        AutoTuneInputs inputs{};
        inputs.hwnd = hwnd;
        inputs.gpuAdapterName = renderer.adapterName();
        inputs.hardwareDecodeActive = decoder.isHardwareAccelerated();
        inputs.tearingSupported = renderer.tearingSupported();
        inputs.hasGameInput = input.hasGameInputImpulseTriggers();
        inputs.connectedGamepads = input.connectedGamepadCount();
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
        if (!viewState.autoTuneReport.completed) return;
        config = viewState.autoTuneReport.recommendedConfig;
        if (callbacks.onConfigChanged) {
            callbacks.onConfigChanged();
        }
        showToastOnUiThread("Applied optimal settings (" + viewState.autoTuneReport.summaryTier + ")");
    }

    void startSilentSignInAsync() {
        if (authThread.joinable()) authThread.join();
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
                if (auth) snapshot = auth->state();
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
        if (authThread.joinable()) authThread.join();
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
                // Sleep in short slices so shutdown exits promptly
                for (int waited = 0; waited < pollIntervalMs && !shuttingDown.load(); waited += 200) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (shuttingDown.load()) break;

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
        if (!auth) return;
        config.lastConsoleId = c.serverId;
        ConfigManager::save(config);
        session.connectAsync(StreamMode::RemotePlay, *auth, c.serverId, config);
        showToastOnUiThread("Connecting to " + c.deviceName + "...");
    }

    void connectLastConsoleFromTray() {
        if (!viewState.auth.signedIn || !auth) {
            restoreFromTray();
            return;
        }
        if (!config.lastConsoleId.empty()) {
            restoreFromTray();
            session.connectAsync(StreamMode::RemotePlay, *auth, config.lastConsoleId, config);
            showToastOnUiThread("Connecting to last console...");
        } else if (!viewState.consoles.empty()) {
            restoreFromTray();
            connectConsole(viewState.consoles.front());
        } else {
            restoreFromTray();
        }
    }

    void drainAsyncUpdates() {
        bool doRefreshAfterAuth = false;
        bool consolesJustArrived = false;
        bool doApplyAutoTune = false;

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
        }

        const bool sessionBusy = (viewState.sessionState != SessionState::Disconnected &&
                                  viewState.sessionState != SessionState::Error);
        sessionActiveForUpdater.store(sessionBusy);
        if (restartAfterShutdown.load() && !sessionBusy) {
            running = false;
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
            if (viewState.auth.hasXHome) startRefreshConsolesAsync();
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

        // React to session state transitions on the UI thread
        if (viewState.sessionState != appliedSessionState) {
            const SessionState prev = appliedSessionState;
            appliedSessionState = viewState.sessionState;

            if (appliedSessionState == SessionState::Streaming) {
                viewState.showInStreamDrawer = false;
                startAudioIfStreaming();
                showToastOnUiThread("Stream connected. Press F8 for overlay.");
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

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<AppContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (app) {
        const bool streamingNoOverlay =
            (app->viewState.sessionState == SessionState::Streaming && !app->viewState.showInStreamDrawer);

        const bool uiHandled = app->ui.handleWndProc(hwnd, msg, wParam, lParam);

        if (streamingNoOverlay) {
            if (app->input.handleWindowMessage(hwnd, msg, wParam, lParam)) {
                return 0;
            }
        } else {
            const bool isKeyDown = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            if (isKeyDown && wParam == VK_ESCAPE &&
                app->viewState.sessionState == SessionState::Streaming &&
                app->viewState.showInStreamDrawer) {
                app->viewState.showInStreamDrawer = false;
                return 0;
            }
            const bool isFnKey = isKeyDown && (wParam >= VK_F1 && wParam <= VK_F12);
            const bool isKeyStateSync = (msg == WM_KEYUP || msg == WM_SYSKEYUP || msg == WM_KILLFOCUS);
            if (isKeyStateSync || (isKeyDown && (!app->ui.wantsKeyboard() || isFnKey))) {
                if (app->input.handleWindowMessage(hwnd, msg, wParam, lParam)) {
                    return 0;
                }
            }
            if (uiHandled) {
                return 0;
            }
        }
    }

    switch (msg) {
        case WM_SIZE: {
            if (app) {
                if (wParam == SIZE_MINIMIZED) {
                    if (app->config.minimizeToTray && app->trayAdded) {
                        ShowWindow(hwnd, SW_HIDE);
                    }
                    return 0;
                }
                const uint32_t w = LOWORD(lParam);
                const uint32_t h = HIWORD(lParam);
                if (w > 0 && h > 0) {
                    app->renderer.resize(w, h);
                }
            }
            return 0;
        }

        case kWmTrayIcon: {
            if (!app) return 0;
            if (lParam == WM_LBUTTONDBLCLK || lParam == WM_LBUTTONUP) {
                app->restoreFromTray();
            } else if (lParam == WM_RBUTTONUP) {
                POINT pt{};
                GetCursorPos(&pt);
                HMENU menu = CreatePopupMenu();
                if (menu) {
                    AppendMenuW(menu, MF_STRING, kCmdTrayShow, L"Show XcitedStream");
                    AppendMenuW(menu, MF_STRING, kCmdTrayConnectLast, L"Connect Last Console");
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kCmdTrayExit, L"Exit");
                    SetForegroundWindow(hwnd);
                    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
                    DestroyMenu(menu);
                    if (cmd == kCmdTrayShow) {
                        app->restoreFromTray();
                    } else if (cmd == kCmdTrayConnectLast) {
                        app->connectLastConsoleFromTray();
                    } else if (cmd == kCmdTrayExit) {
                        app->running = false;
                        PostQuitMessage(0);
                    }
                }
            }
            return 0;
        }

        case WM_CLOSE:
            if (app) {
                app->running = false;
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            if (app) {
                app->running = false;
            }
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace

} // namespace xcited

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR lpCmdLine, int nCmdShow) {
    using namespace xcited;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    timeBeginPeriod(1);
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    const std::string appDir = ConfigManager::getAppDataDir();
    std::error_code ec;
    std::filesystem::create_directories(appDir, ec);
    Logger::instance().init(appDir + "\\xcitedstream.log");
    LOG_INFO("App", "XcitedStream v" + AutoUpdater::currentVersion() + " (" + AutoUpdater::currentCommit() + ") starting up...");
    AutoUpdater::cleanupPreviousUpdate();

    auto app = std::make_unique<AppContext>();
    app->config = ConfigManager::load();
    app->cli = ConfigManager::parseCommandLineW(lpCmdLine ? lpCmdLine : L"");
    app->cliAutoConnectPending =
        !app->cli.connectConsoleId.empty() || !app->cli.launchCloudTitleId.empty() || app->cli.autoConnectLast;

    // Register Win32 window class with embedded custom XcitedStream icon
    HICON appIconLarge = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON appIconSmall = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = appIconLarge ? appIconLarge : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = appIconSmall ? appIconSmall : wc.hIcon;
    wc.lpszClassName = L"XcitedStreamWindowClass";
    RegisterClassExW(&wc);

    constexpr int kInitW = 1440;
    constexpr int kInitH = 860;
    app->hwnd = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"XcitedStream",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        kInitW, kInitH,
        nullptr, nullptr, hInstance, nullptr);

    if (!app->hwnd) {
        LOG_ERROR("App", "Failed to create Win32 window.");
        if (SUCCEEDED(comHr)) CoUninitialize();
        timeEndPeriod(1);
        return -1;
    }

    SetWindowLongPtrW(app->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app.get()));

    // Dark Win32 title bar
    BOOL useDark = TRUE;
    if (FAILED(DwmSetWindowAttribute(app->hwnd, kDwmwaUseImmersiveDarkMode, &useDark, sizeof(useDark)))) {
        DwmSetWindowAttribute(app->hwnd, kDwmwaUseImmersiveDarkModeLegacy, &useDark, sizeof(useDark));
    }

    // Initialize D3D11 Renderer, Hardware H.264 Decoder, ImGui, Input, and Auth
    RECT clientRc{};
    GetClientRect(app->hwnd, &clientRc);
    const uint32_t initW = std::max<uint32_t>(1, static_cast<uint32_t>(clientRc.right - clientRc.left));
    const uint32_t initH = std::max<uint32_t>(1, static_cast<uint32_t>(clientRc.bottom - clientRc.top));

    if (!app->renderer.init(app->hwnd, initW, initH, app->config.video.allowTearing)) {
        MessageBoxW(app->hwnd, L"Failed to initialize Direct3D 11 Renderer.", L"XcitedStream", MB_ICONERROR);
        DestroyWindow(app->hwnd);
        if (SUCCEEDED(comHr)) CoUninitialize();
        timeEndPeriod(1);
        return -1;
    }

    if (!app->decoder.init(app->renderer.device(), 1920, 1080)) {
        LOG_WARN("App", "Media Foundation H.264 decoder init warning: " + app->decoder.lastError());
    }

    if (!app->ui.init(app->hwnd, app->renderer.device(), app->renderer.context())) {
        LOG_ERROR("App", "Failed to initialize ImGui UI.");
    }

    app->input.init(app->hwnd);
    app->input.updateSettings(app->config.input, app->config.hotkeys);

    app->auth = std::make_unique<XboxAuth>(appDir + "\\tokens.vault");
    if (!app->config.forceRegionIp.empty()) {
        app->auth->setRegionIpOverride(app->config.forceRegionIp);
    }
    if (!app->config.preferredRegion.empty()) {
        app->auth->setPreferredRegion(app->config.preferredRegion);
    }

    app->viewState.gpuAdapterName = app->renderer.adapterName();
    app->viewState.hasImpulseTriggers = app->input.hasGameInputImpulseTriggers();

    // Wire audio recording PCM feed
    app->audio.setRecordedPcmCallback([ctx = app.get()](const float* pcm, size_t frames, uint32_t sr) {
        if (ctx->capture.isRecording()) {
            ctx->capture.pushAudioPcmFloat(pcm, frames, sr);
        }
    });

    // Start dedicated hardware H.264 decode thread before wiring WebRTC callbacks
    app->startVideoDecodeThread();

    // Wire StreamSession callbacks (non-blocking enqueue so libdatachannel never stalls on D3D11/MF)
    app->session.setVideoFrameCallback([ctx = app.get()](AssembledVideoFrame&& frame) {
        if (frame.annexBData.empty() || !ctx->videoThreadRunning.load()) return;
        {
            std::lock_guard<std::mutex> lock(ctx->videoQueueMutex);
            if (frame.isKeyframe) {
                // Keyframe supersedes any older queued frames for instant low-latency recovery
                ctx->videoQueue.clear();
            } else if (ctx->videoQueue.size() >= 3) {
                // Keep queue tiny so decode latency never accumulates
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

    // Wire InputManager callbacks
    app->input.setMouseCallback([ctx = app.get()](const MouseInputEvent& ev) {
        ctx->session.queueMouseEvent(ev);
    });
    app->input.setKeyboardCallback([ctx = app.get()](const KeyboardInputEvent& ev) {
        ctx->session.queueKeyboardEvent(ev);
    });
    app->input.setHotkeyCallback([ctx = app.get()](HotkeyAction action) {
        switch (action) {
            case HotkeyAction::ToggleOverlay:
                if (ctx->viewState.sessionState == SessionState::Streaming) {
                    ctx->viewState.showInStreamDrawer = !ctx->viewState.showInStreamDrawer;
                }
                break;
            case HotkeyAction::TogglePerfHud:
                ctx->config.showPerfHud = !ctx->config.showPerfHud;
                ConfigManager::save(ctx->config);
                ctx->showToastOnUiThread(ctx->config.showPerfHud ? "Performance HUD enabled" : "Performance HUD hidden");
                break;
            case HotkeyAction::ToggleFullscreen:
                ctx->toggleFullscreen();
                break;
            case HotkeyAction::Screenshot:
                ctx->takeScreenshot();
                break;
            case HotkeyAction::ToggleRecord:
                ctx->toggleRecording();
                break;
            case HotkeyAction::XboxGuide:
                if (ctx->viewState.sessionState == SessionState::Streaming) {
                    ctx->session.sendGuideButtonPulse();
                    ctx->showToastOnUiThread("Sent Xbox Guide button");
                }
                break;
            case HotkeyAction::ToggleMicMute:
                ctx->config.audio.micMuted = !ctx->config.audio.micMuted;
                ctx->audio.updateSettings(ctx->config.audio);
                ConfigManager::save(ctx->config);
                ctx->showToastOnUiThread(ctx->config.audio.micMuted ? "Microphone muted" : "Microphone unmuted");
                break;
            case HotkeyAction::QuickDisconnect:
                if (ctx->viewState.sessionState != SessionState::Disconnected) {
                    ctx->session.disconnect();
                    ctx->showToastOnUiThread("Disconnected from stream");
                }
                break;
            default:
                break;
        }
    });

    // Wire UI callbacks
    app->callbacks.onStartSignIn = [ctx = app.get()]() {
        ctx->startDeviceCodeSignInAsync();
    };
    app->callbacks.onSignOut = [ctx = app.get()]() {
        ctx->session.disconnect();
        {
            std::lock_guard<std::mutex> lock(ctx->authOpMutex);
            if (ctx->auth) ctx->auth->signOut();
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
            if (ctx->activeAudioExclusive != ctx->config.audio.exclusiveMode) {
                ctx->audio.startPlayback(ctx->config.audio);
                ctx->activeAudioExclusive = ctx->config.audio.exclusiveMode;
            }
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
        ctx->toggleRecording();
    };
    app->callbacks.onSendGuideButton = [ctx = app.get()]() {
        ctx->session.sendGuideButtonPulse();
    };
    app->callbacks.onRequestKeyframe = [ctx = app.get()]() {
        ctx->session.requestKeyframe(true);
        ctx->showToastOnUiThread("Keyframe requested");
    };
    app->callbacks.onToggleFullscreen = [ctx = app.get()]() {
        ctx->toggleFullscreen();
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

    // Add system tray icon & display window
    app->addTrayIcon();
    if (app->cli.minimized) {
        ShowWindow(app->hwnd, SW_HIDE);
    } else {
        ShowWindow(app->hwnd, nCmdShow);
        UpdateWindow(app->hwnd);
        if (app->cli.fullscreen || app->config.startFullscreen) {
            app->toggleFullscreen();
        }
    }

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

    // Main non-blocking 60+ fps Win32 / D3D11 / ImGui render loop
    auto fpsWindowStart = std::chrono::steady_clock::now();
    uint64_t fpsFramesAtStart = 0;
    double smoothedFps = 0.0;

    MSG msg{};
    while (app->running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                app->running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!app->running) break;

        app->drainAsyncUpdates();
        if (!app->running) break;

        const bool isStreaming = (app->viewState.sessionState == SessionState::Streaming);
        if (!isStreaming && app->config.updates.autoCheck && !app->updateWorkerRunning.load() &&
            monotonicNowSec() >= app->nextPeriodicUpdateCheckSec) {
            app->nextPeriodicUpdateCheckSec = monotonicNowSec() + 900.0;
            app->startUpdateCheckAsync(true, false, 0);
        }
        app->input.setStreamingActive(isStreaming, app->viewState.showInStreamDrawer);

        // Keep gamepad count fresh on launcher screen too
        if (!isStreaming) {
            app->input.pollGamepads();
        } else {
            app->input.tickRumbleDecay();
        }
        app->viewState.connectedGamepads = app->input.connectedGamepadCount();
        app->viewState.isRecording = app->capture.isRecording();
        app->viewState.recordingDurationSec = app->capture.recordingDurationSec();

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
        }
        stats.hardwareDecoderName = stats.hardwareDecodeActive ? "NVDEC/DXVA" : "SW";

        const auto nowTp = std::chrono::steady_clock::now();
        const double elapsedSec = std::chrono::duration<double>(nowTp - fpsWindowStart).count();
        if (elapsedSec >= 0.5) {
            const uint64_t deltaFrames = curDecodedFrames - fpsFramesAtStart;
            smoothedFps = static_cast<double>(deltaFrames) / elapsedSec;
            fpsFramesAtStart = curDecodedFrames;
            fpsWindowStart = nowTp;
        }
        stats.fps = smoothedFps;
        stats.rtxVsrActive = app->renderer.rtxVsrActive();
        stats.tearingEnabled = app->renderer.tearingSupported() && app->config.video.allowTearing && !app->config.video.vsync;
        app->viewState.stats = stats;

        // Sleep lightly if hidden in tray to save GPU/CPU
        if (!IsWindowVisible(app->hwnd) || IsIconic(app->hwnd)) {
            Sleep(16);
            continue;
        }

        app->renderer.renderFrame(
            app->config.video,
            [ctx = app.get()]() {
                ctx->ui.render(ctx->config, ctx->viewState, ctx->callbacks);
            },
            app->viewState.stats);

        // Feed rendered video frames to MediaCapture on the D3D11 render thread when recording
        if (app->capture.isRecording() && isStreaming && curDecodedFrames != app->lastRecordedFrameCount) {
            app->lastRecordedFrameCount = curDecodedFrames;
            std::vector<uint8_t> bgra;
            uint32_t w = 0, h = 0;
            if (app->renderer.captureCurrentFrameBGRA(bgra, w, h) && !bgra.empty()) {
                app->capture.pushVideoFrameBGRA(bgra.data(), w, h);
            }
        }

        // Event-driven low-latency frame pacing:
        // Avoid spinning at 2000+ FPS (which starves D3D11VA/NVDEC and saturates GPU queues).
        // Wakes in <0.1ms the instant NVDEC submits a new frame OR Win32 input arrives!
        if (!isStreaming || !app->config.video.vsync) {
            app->renderer.waitForFrameOrInput(app->ui.isAnimating() ? 8u : 16u);
        }
    }

    // Clean shutdown
    LOG_INFO("App", "XcitedStream shutting down...");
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
    app->removeTrayIcon();
    app->input.shutdown();
    app->ui.shutdown();
    app->decoder.shutdown();
    app->renderer.shutdown();
    app.reset();

    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
    timeEndPeriod(1);

    if (relaunchUpdated) {
        AutoUpdater::relaunchWindows();
    }
    return 0;
}
