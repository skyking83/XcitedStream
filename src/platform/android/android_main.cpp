#include "core/types.h"
#include "core/logger.h"
#include "core/config.h"
#include "core/auto_tuner.h"
#include "core/auto_updater.h"
#include "auth/xbox_auth.h"
#include "protocol/gssv_client.h"
#include "webrtc/stream_session.h"
#include "ui/ui_manager.h"
#include "platform/android/android_bridge.h"
#include "platform/android/android_gl_renderer.h"
#include "platform/android/android_mediacodec_decoder.h"
#include "platform/android/android_audio_engine.h"
#include "platform/android/android_input_manager.h"

#ifdef __ANDROID__

#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>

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

double monotonicNowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint32_t monotonicNowMs32() {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    return static_cast<uint32_t>(ms & 0xFFFFFFFFull);
}

std::string jstrToUtf8(JNIEnv* env, jstring s) {
    if (!env || !s) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    if (!c) return {};
    std::string out(c);
    env->ReleaseStringUTFChars(s, c);
    return out;
}

struct TouchEventItem {
    float x = 0.0f;
    float y = 0.0f;
    bool down = false;
};

struct AndroidAppContext {
    AppConfig config;
    UiViewState viewState;
    UiCallbacks callbacks;

    AndroidGlRenderer renderer;
    AndroidMediaCodecDecoder decoder;
    AndroidAudioEngine audio;
    AndroidInputManager input;
    UiManager ui;
    std::unique_ptr<XboxAuth> auth;
    StreamSession session;

    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> renderRunning{false};
    std::atomic<bool> videoThreadRunning{false};
    std::atomic<bool> updateWorkerRunning{false};

    // Surface lifecycle synchronization between Android UI thread and native EGL renderThread
    std::mutex surfaceMutex;
    std::condition_variable surfaceCv;
    ANativeWindow* pendingWindow = nullptr;
    uint32_t pendingWidth = 1280;
    uint32_t pendingHeight = 720;
    float pendingDensity = 2.5f;
    bool hasPendingSurfaceAttach = false;
    bool hasPendingSurfaceResize = false;
    bool hasPendingSurfaceDetach = false;
    bool surfaceDetachAck = false;
    bool eglInitialized = false;

    // Frame wake signal from decode thread / touch events -> render thread
    std::mutex wakeMutex;
    std::condition_variable wakeCv;
    std::atomic<bool> frameReadyWake{false};

    // Touch input queue & multi-touch snapshot (UI thread -> render thread)
    std::mutex touchMutex;
    std::deque<TouchEventItem> touchQueue;
    std::vector<UiManager::TouchPointer> pendingMultiTouch;
    FoldState pendingFoldState;
    bool hasPendingFoldState = false;
    std::atomic<bool> toggleDrawerRequested{false};
    std::atomic<bool> cancelUpdateDownload{false};

    // Async UI state updates
    std::mutex asyncMutex;
    std::mutex authOpMutex;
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
    bool triggerAutoRefreshAfterAuth = false;
    bool hasPendingAutoTune = false;
    bool pendingAutoTuneAutoApply = false;
    AutoTuneReport pendingAutoTune;
    bool hasPendingUpdateStatus = false;
    UpdateStatus pendingUpdateStatus;

    // Decode stats
    std::mutex decodeStatsMutex;
    uint64_t decodedFrameCount = 0;
    double lastDecodeTimeMs = 0.0;
    uint32_t lastVideoWidth = 0;
    uint32_t lastVideoHeight = 0;
    bool lastHardwareDecode = true;
    SessionState appliedSessionState = SessionState::Disconnected;

    // Bounded 3-frame H.264 decode queue
    std::mutex videoQueueMutex;
    std::condition_variable videoQueueCv;
    std::deque<AssembledVideoFrame> videoQueue;

    std::thread renderThread;
    std::thread videoDecodeThread;
    std::thread authThread;
    std::thread consolesThread;
    std::thread autoTuneThread;
    std::thread updateThread;

    void wakeRenderThread() {
        frameReadyWake.store(true, std::memory_order_release);
        wakeCv.notify_one();
    }

    void postToast(const std::string& msg) {
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            pendingToast = msg;
            hasPendingToast = true;
        }
        wakeRenderThread();
    }

    void showToastOnRenderThread(const std::string& msg, double durationSec = 3.5) {
        viewState.toastMessage = msg;
        viewState.toastExpireTimeSec = monotonicNowSec() + durationSec;
    }

    void startVideoDecodeThread() {
        if (videoDecodeThread.joinable()) return;
        videoThreadRunning.store(true);
        videoDecodeThread = std::thread([this]() {
            pthread_setname_np(pthread_self(), "xcited-vdec");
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

                if (frame.annexBData.empty() || !decoder.isInitialized()) {
                    continue;
                }

                const uint32_t submittedMs = monotonicNowMs32();
                const uint64_t ts100ns = static_cast<uint64_t>(frame.rtpTimestamp) * 10000000ull / 90000ull;

                AndroidDecodedFrameInfo info{};
                const bool gotFrame = decoder.decode(
                    frame.annexBData.data(), frame.annexBData.size(), ts100ns, info);
                const uint32_t decodedMs = monotonicNowMs32();

                if (gotFrame) {
                    renderer.notifyVideoFrame(info.width, info.height);
                    wakeRenderThread();
                    const uint32_t renderedMs = monotonicNowMs32();

                    {
                        std::lock_guard<std::mutex> lock(decodeStatsMutex);
                        decodedFrameCount++;
                        lastDecodeTimeMs = info.decodeTimeMs;
                        lastVideoWidth = info.width;
                        lastVideoHeight = info.height;
                        lastHardwareDecode = info.hardwareDecoded;
                    }

                    VideoFrameMetadata meta{};
                    meta.serverDataKey = frame.rtpTimestamp;
                    meta.firstPacketArrivalMs =
                        static_cast<uint32_t>(static_cast<uint64_t>(frame.firstPacketArrivalMs) & 0xFFFFFFFFull);
                    meta.submittedTimeMs = submittedMs;
                    meta.decodedTimeMs = decodedMs;
                    meta.renderedTimeMs = renderedMs;
                    session.queueVideoFrameMetadata(meta);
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

    void stopStreamMedia() {
        audio.stopPlayback();
        {
            std::lock_guard<std::mutex> lock(videoQueueMutex);
            videoQueue.clear();
        }
        decoder.flush();
        renderer.clearFrame();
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
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingAuth = snapshot;
                hasPendingAuth = true;
                pendingAuthStatus = ok ? ("Signed in as " + snapshot.gamertag) : "";
                hasPendingAuthStatus = true;
                if (ok) triggerAutoRefreshAfterAuth = true;
            }
            wakeRenderThread();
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
                if (auth) started = auth->startDeviceCodeFlow(dcInfo, err);
            }
            if (!started) {
                {
                    std::lock_guard<std::mutex> lock(asyncMutex);
                    pendingAuthStatus = "Sign-in failed: " + err;
                    hasPendingAuthStatus = true;
                    pendingDeviceCodeActive = false;
                    hasPendingDeviceCode = true;
                }
                wakeRenderThread();
                return;
            }

            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingDeviceCode = dcInfo;
                pendingDeviceCodeActive = true;
                hasPendingDeviceCode = true;
                pendingAuthStatus = "Open microsoft.com/link and enter the code above...";
                hasPendingAuthStatus = true;
            }
            wakeRenderThread();

            const int pollIntervalMs = std::max(2, dcInfo.intervalSec) * 1000;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(dcInfo.expiresIn);

            while (!shuttingDown.load() && std::chrono::steady_clock::now() < deadline) {
                for (int waited = 0; waited < pollIntervalMs && !shuttingDown.load(); waited += 200) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (shuttingDown.load()) return;

                int pollRc = 0;
                AuthState snapshot;
                {
                    std::lock_guard<std::mutex> lock(authOpMutex);
                    if (auth) {
                        pollRc = auth->pollDeviceCodeOnce(dcInfo.deviceCode, err);
                        snapshot = auth->state();
                    }
                }
                if (pollRc > 0) {
                    {
                        std::lock_guard<std::mutex> lock(asyncMutex);
                        pendingAuth = snapshot;
                        hasPendingAuth = true;
                        pendingDeviceCodeActive = false;
                        hasPendingDeviceCode = true;
                        pendingAuthStatus = "Signed in as " + snapshot.gamertag;
                        hasPendingAuthStatus = true;
                        triggerAutoRefreshAfterAuth = true;
                        pendingToast = "Signed in as " + snapshot.gamertag;
                        hasPendingToast = true;
                    }
                    wakeRenderThread();
                    return;
                }
                if (pollRc < 0) {
                    {
                        std::lock_guard<std::mutex> lock(asyncMutex);
                        pendingDeviceCodeActive = false;
                        hasPendingDeviceCode = true;
                        pendingAuthStatus = "Sign-in failed: " + err;
                        hasPendingAuthStatus = true;
                    }
                    wakeRenderThread();
                    return;
                }
            }
        });
    }

    void startRefreshConsolesAsync() {
        if (!auth || !viewState.auth.hasXHome) return;
        if (consolesThread.joinable()) consolesThread.join();
        viewState.loadingConsoles = true;
        const StreamingToken token = viewState.auth.xHomeToken;
        const VideoSettings vid = config.video;
        consolesThread = std::thread([this, token, vid]() {
            GssvClient gssv;
            std::vector<ConsoleInfo> list;
            std::string err;
            const bool ok = gssv.listConsoles(token, vid, list, err);
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingConsoles = std::move(list);
                hasPendingConsoles = true;
                if (!ok && !err.empty()) {
                    pendingToast = "Console refresh: " + err;
                    hasPendingToast = true;
                }
            }
            wakeRenderThread();
        });
    }

    void startAutoTuneAsync(bool autoApply) {
        if (autoTuneThread.joinable()) autoTuneThread.join();
        viewState.autoTuneRunning = true;
        viewState.showAutoTuneCard = true;

        AutoTuneInputs inputs{};
        inputs.gpuAdapterName = renderer.adapterName();
        inputs.hardwareDecodeActive = decoder.isHardwareAccelerated();
        inputs.tearingSupported = false;
        inputs.hasGameInput = false;
        inputs.connectedGamepads = input.connectedGamepadCount();
        inputs.displayWidth = renderer.backbufferWidth();
        inputs.displayHeight = renderer.backbufferHeight();
        inputs.displayRefreshHz = androidGetDisplayRefreshHz();
        if (viewState.auth.hasXHome && !viewState.auth.xHomeToken.baseUri.empty()) {
            inputs.gssvBaseUri = viewState.auth.xHomeToken.baseUri;
        }
        if (!viewState.consoles.empty()) {
            inputs.hasConsole = true;
            inputs.targetConsole = viewState.consoles.front();
        }
        const AppConfig baseCfg = config;
        autoTuneThread = std::thread([this, inputs, baseCfg, autoApply]() {
            AutoTuneReport rep = AutoTuner::runFullSuite(inputs, baseCfg);
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingAutoTune = std::move(rep);
                pendingAutoTuneAutoApply = autoApply;
                hasPendingAutoTune = true;
            }
            wakeRenderThread();
        });
    }

    void startUpdateCheckAsync(bool manualTrigger) {
        if (updateWorkerRunning.exchange(true)) return;
        if (updateThread.joinable()) updateThread.join();
        const std::string repo = config.updates.repo.empty() ? AutoUpdater::defaultRepo() : config.updates.repo;
        updateThread = std::thread([this, repo, manualTrigger]() {
            const std::string token = AutoUpdater::resolveEffectiveToken();
            const UpdateCheckResult res = AutoUpdater::checkForUpdates(repo, token);
            UpdateStatus st{};
            if (!res.ok) {
                st.phase = manualTrigger ? UpdatePhase::Error : UpdatePhase::Idle;
                st.errorText = res.error;
            } else if (!res.updateAvailable) {
                st.phase = UpdatePhase::UpToDate;
                st.available = res.info;
                st.statusText = "Up to date (v" + AutoUpdater::currentVersion() + " · " + AutoUpdater::currentCommit() + ")";
                if (manualTrigger) {
                    postToast("XcitedStream is up to date (" + AutoUpdater::currentCommit() + ")");
                }
            } else {
                st.phase = UpdatePhase::Available;
                st.available = res.info;
                st.statusText = "New Android APK available (" + res.info.shortCommit + ")";
                postToast("Update available (" + res.info.shortCommit + ") — tap Update & Restart!");
            }
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingUpdateStatus = std::move(st);
                hasPendingUpdateStatus = true;
            }
            updateWorkerRunning.store(false);
            wakeRenderThread();
        });
    }

    void startUpdateInstallAsync() {
        const UpdateInfo info = viewState.updateStatus.available;
        if (info.downloadUrl.empty()) {
            const std::string repo = config.updates.repo.empty() ? AutoUpdater::defaultRepo() : config.updates.repo;
            androidOpenUrl("https://github.com/" + repo + "/releases/latest");
            return;
        }
        if (updateWorkerRunning.exchange(true)) return;
        if (updateThread.joinable()) updateThread.join();
        cancelUpdateDownload.store(false);

        auto pushStatus = [this](const UpdateStatus& st) {
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingUpdateStatus = st;
                hasPendingUpdateStatus = true;
            }
            wakeRenderThread();
        };

        updateThread = std::thread([this, info, pushStatus]() {
            UpdateStatus st{};
            st.phase = UpdatePhase::Downloading;
            st.available = info;
            st.totalBytes = info.assetSizeBytes;
            st.statusText = "Downloading APK (" + info.shortCommit + ")...";
            pushStatus(st);

            const std::string token = AutoUpdater::resolveEffectiveToken();
            std::string stagedPath;
            std::string err;
            bool cancelled = false;
            const bool dlOk = AutoUpdater::downloadAndStage(
                info,
                token,
                stagedPath,
                err,
                cancelled,
                [&](uint64_t downloaded, uint64_t total) -> bool {
                    if (cancelUpdateDownload.load() || shuttingDown.load()) return false;
                    st.downloadedBytes = downloaded;
                    if (total > 0) st.totalBytes = total;
                    pushStatus(st);
                    return true;
                });

            if (cancelled) {
                st.phase = UpdatePhase::Available;
                st.statusText = "Download cancelled.";
                pushStatus(st);
                updateWorkerRunning.store(false);
                return;
            }
            if (!dlOk) {
                st.phase = UpdatePhase::Error;
                st.errorText = err;
                pushStatus(st);
                postToast("Update download failed: " + err);
                updateWorkerRunning.store(false);
                return;
            }

            st.phase = UpdatePhase::Applying;
            st.statusText = "SHA-256 verified! Opening Android installer...";
            pushStatus(st);

            std::string applyErr;
            if (!AutoUpdater::applyStagedUpdate(stagedPath, info, applyErr)) {
                st.phase = UpdatePhase::Available;
                st.errorText = applyErr;
                pushStatus(st);
                postToast(applyErr);
            } else {
                st.phase = UpdatePhase::ReadyToRestart;
                st.statusText = "Tap Install in Android's dialog to finish updating.";
                pushStatus(st);
                postToast("Android installer opened — tap Update!");
            }
            updateWorkerRunning.store(false);
        });
    }

    void connectConsole(const ConsoleInfo& c) {
        if (!auth) return;
        config.lastConsoleId = c.serverId;
        ConfigManager::save(config);
        session.connectAsync(StreamMode::RemotePlay, *auth, c.serverId, config);
        showToastOnRenderThread("Connecting to " + c.deviceName + "...");
    }

    void drainAsyncUpdates() {
        bool doRefreshAfterAuth = false;
        bool doApplyAutoTune = false;
        bool consolesJustArrived = false;
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            if (hasPendingAuth) { viewState.auth = pendingAuth; hasPendingAuth = false; }
            if (hasPendingAuthStatus) { viewState.authStatusText = pendingAuthStatus; hasPendingAuthStatus = false; }
            if (hasPendingDeviceCode) {
                viewState.deviceCodeActive = pendingDeviceCodeActive;
                if (pendingDeviceCodeActive) viewState.deviceCode = pendingDeviceCode;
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
            if (hasPendingToast) { showToastOnRenderThread(pendingToast); hasPendingToast = false; }
            if (hasPendingAutoTune) {
                viewState.autoTuneReport = std::move(pendingAutoTune);
                viewState.autoTuneRunning = false;
                viewState.showAutoTuneCard = true;
                doApplyAutoTune = pendingAutoTuneAutoApply;
                hasPendingAutoTune = false;
            }
            if (hasPendingUpdateStatus) {
                viewState.updateStatus = std::move(pendingUpdateStatus);
                hasPendingUpdateStatus = false;
            }
            if (triggerAutoRefreshAfterAuth) {
                triggerAutoRefreshAfterAuth = false;
                doRefreshAfterAuth = true;
            }
        }

        if (toggleDrawerRequested.exchange(false)) {
            if (viewState.sessionState == SessionState::Streaming) {
                viewState.showInStreamDrawer = !viewState.showInStreamDrawer;
            }
        }

        if (doApplyAutoTune && viewState.autoTuneReport.completed) {
            config = viewState.autoTuneReport.recommendedConfig;
            config.autoTuneHasRun = true;
            if (callbacks.onConfigChanged) callbacks.onConfigChanged();
            showToastOnRenderThread("Applied optimal settings (" + viewState.autoTuneReport.summaryTier + ")");
        }

        if (consolesJustArrived && config.autoTuneOnStartup && !config.autoTuneHasRun && !viewState.autoTuneRunning) {
            config.autoTuneHasRun = true;
            ConfigManager::save(config);
            startAutoTuneAsync(true);
        }

        if (doRefreshAfterAuth && viewState.auth.signedIn && viewState.auth.hasXHome) {
            startRefreshConsolesAsync();
        }

        if (viewState.sessionState != appliedSessionState) {
            const SessionState prev = appliedSessionState;
            appliedSessionState = viewState.sessionState;
            if (appliedSessionState == SessionState::Streaming) {
                viewState.showInStreamDrawer = false;
                viewState.tabletopOverrideSet = false;
                androidSetStreamingPerfMode(true);
                audio.startPlayback(config.audio);
                showToastOnRenderThread("Stream connected. Press View+Menu or Back for overlay.");
            } else if (prev == SessionState::Streaming &&
                       (appliedSessionState == SessionState::Disconnected ||
                        appliedSessionState == SessionState::Error)) {
                viewState.showInStreamDrawer = false;
                androidSetStreamingPerfMode(false);
                input.setVirtualGamepadState(GamepadState{}, false);
                stopStreamMedia();
                session.disconnect();
                if (!viewState.sessionStatusText.empty() && viewState.sessionStatusText != "Disconnected") {
                    showToastOnRenderThread(viewState.sessionStatusText, 6.0);
                }
            }
        }
    }

    void wireCallbacks() {
        input.setOverlayToggleCallback([this]() {
            toggleDrawerRequested.store(true);
            wakeRenderThread();
        });

        session.setVideoFrameCallback([this](AssembledVideoFrame&& frame) {
            if (frame.annexBData.empty() || !videoThreadRunning.load()) return;
            {
                std::lock_guard<std::mutex> lock(videoQueueMutex);
                if (frame.isKeyframe) {
                    videoQueue.clear();
                } else if (videoQueue.size() >= 3) {
                    videoQueue.pop_front();
                }
                videoQueue.push_back(std::move(frame));
            }
            videoQueueCv.notify_one();
        });

        session.setAudioPacketCallback([this](const uint8_t* opusData, size_t size, uint32_t) {
            audio.pushIncomingOpus(opusData, size);
        });

        session.setRumbleCallback([this](const RumbleCommand& cmd) {
            input.applyRumble(cmd);
        });

        session.setGamepadPollCallback([this]() {
            return input.pollGamepads();
        });

        session.setStateCallback([this](SessionState s, const std::string& statusText) {
            {
                std::lock_guard<std::mutex> lock(asyncMutex);
                pendingSessionState = s;
                pendingSessionStatus = statusText;
                hasPendingSessionState = true;
            }
            wakeRenderThread();
        });

        callbacks.onStartSignIn = [this]() { startDeviceCodeSignInAsync(); };
        callbacks.onSignOut = [this]() {
            session.disconnect();
            {
                std::lock_guard<std::mutex> lock(authOpMutex);
                if (auth) auth->signOut();
            }
            viewState.auth = AuthState{};
            viewState.consoles.clear();
            viewState.deviceCodeActive = false;
            viewState.authStatusText = "Signed out.";
            showToastOnRenderThread("Signed out of Xbox Network");
        };
        callbacks.onRefreshConsoles = [this]() { startRefreshConsolesAsync(); };
        callbacks.onConnectConsole = [this](const ConsoleInfo& c) { connectConsole(c); };
        callbacks.onDisconnect = [this]() {
            session.disconnect();
            viewState.sessionState = SessionState::Disconnected;
            viewState.sessionStatusText.clear();
        };
        callbacks.onConfigChanged = [this]() {
            ConfigManager::save(config);
            input.updateSettings(config.input);
            audio.updateSettings(config.audio);
            if (viewState.sessionState == SessionState::Streaming) {
                session.updateVideoSettings(config.video);
            }
        };
        callbacks.onTakeScreenshot = [this]() {
            showToastOnRenderThread("Use Android Power+VolDown for screenshots.");
        };
        callbacks.onToggleRecording = [this]() {
            showToastOnRenderThread("Use Android Screen Recorder from Quick Settings.");
        };
        callbacks.onSendGuideButton = [this]() {
            session.sendGuideButtonPulse();
            showToastOnRenderThread("Sent Xbox Guide button");
        };
        callbacks.onRequestKeyframe = [this]() {
            session.requestKeyframe(true);
            showToastOnRenderThread("Keyframe requested");
        };
        callbacks.onToggleFullscreen = [this]() {
            showToastOnRenderThread("Immersive fullscreen active.");
        };
        callbacks.onRunAutoTune = [this](bool autoApply) { startAutoTuneAsync(autoApply); };
        callbacks.onApplyAutoTune = [this]() {
            if (viewState.autoTuneReport.completed) {
                config = viewState.autoTuneReport.recommendedConfig;
                if (callbacks.onConfigChanged) callbacks.onConfigChanged();
                showToastOnRenderThread("Applied optimal settings (" + viewState.autoTuneReport.summaryTier + ")");
            }
        };
        callbacks.onCheckUpdates = [this]() { startUpdateCheckAsync(true); };
        callbacks.onInstallUpdate = [this]() { startUpdateInstallAsync(); };
        callbacks.onCancelUpdate = [this]() { cancelUpdateDownload.store(true); };
    }

    void runRenderLoop() {
        pthread_setname_np(pthread_self(), "xcited-render");

        auto fpsWindowStart = std::chrono::steady_clock::now();
        uint64_t fpsFramesAtStart = 0;
        double smoothedFps = 0.0;

        while (renderRunning.load()) {
            // Process pending Android Surface lifecycle events (attach, live fold/unfold resize, detach)
            {
                std::unique_lock<std::mutex> lock(surfaceMutex);
                if (hasPendingSurfaceDetach) {
                    hasPendingSurfaceDetach = false;
                    renderer.detachSurface();
                    surfaceDetachAck = true;
                    surfaceCv.notify_all();
                }
                if (hasPendingSurfaceAttach) {
                    hasPendingSurfaceAttach = false;
                    ANativeWindow* win = pendingWindow;
                    pendingWindow = nullptr;
                    const uint32_t w = pendingWidth;
                    const uint32_t h = pendingHeight;
                    const float dens = pendingDensity;
                    lock.unlock();

                    if (win) {
                        if (!eglInitialized) {
                            if (renderer.init(win, w, h)) {
                                eglInitialized = true;
                                viewState.gpuAdapterName = renderer.adapterName();
                                ui.initAndroid(w, h, dens);
                                if (ANativeWindow* codecWin = renderer.videoCodecSurface()) {
                                    decoder.init(codecWin, 1920, 1080);
                                }
                            }
                        } else {
                            renderer.attachSurface(win, w, h);
                            ui.setAndroidViewport(w, h, dens);
                        }
                        ANativeWindow_release(win);
                    }
                    lock.lock();
                }
                if (hasPendingSurfaceResize) {
                    hasPendingSurfaceResize = false;
                    const uint32_t w = pendingWidth;
                    const uint32_t h = pendingHeight;
                    const float dens = pendingDensity;
                    lock.unlock();
                    if (eglInitialized) {
                        renderer.resize(w, h);
                        ui.setAndroidViewport(w, h, dens);
                    }
                    lock.lock();
                }
            }

            if (!eglInitialized || !renderer.hasWindowSurface()) {
                std::unique_lock<std::mutex> lock(wakeMutex);
                wakeCv.wait_for(lock, std::chrono::milliseconds(30));
                continue;
            }

            // Drain queued touch events, multi-touch pointers & foldable posture on the EGL/ImGui thread
            {
                std::deque<TouchEventItem> localTouches;
                std::vector<UiManager::TouchPointer> localPointers;
                bool foldUpdated = false;
                FoldState localFold{};
                {
                    std::lock_guard<std::mutex> lock(touchMutex);
                    localTouches.swap(touchQueue);
                    localPointers = pendingMultiTouch;
                    if (hasPendingFoldState) {
                        localFold = pendingFoldState;
                        hasPendingFoldState = false;
                        foldUpdated = true;
                    }
                }
                if (foldUpdated) {
                    const FoldPosture prevPosture = viewState.foldState.posture;
                    viewState.foldState = localFold;
                    if (prevPosture != localFold.posture) {
                        viewState.tabletopOverrideSet = false;
                        if (localFold.posture == FoldPosture::Tabletop && config.enableFoldableTabletop) {
                            showToastOnRenderThread("Foldable Tabletop Mode active");
                        }
                    }
                }
                for (const auto& t : localTouches) {
                    ui.feedAndroidTouch(t.x, t.y, t.down);
                }
                ui.setAndroidTouchPointers(localPointers);
            }

            // Feed gamepad nav to ImGui when in menus or overlay drawer
            const bool isStreaming = (viewState.sessionState == SessionState::Streaming);
            if (!isStreaming || viewState.showInStreamDrawer) {
                if (input.connectedGamepadCount() > 0) {
                    ui.feedAndroidGamepadNav(input.latestGamepadSnapshot());
                }
            }

            drainAsyncUpdates();

            // Merge live stats for Perf HUD
            StreamStats stats = session.getNetworkStats();
            uint64_t curDecodedFrames = 0;
            {
                std::lock_guard<std::mutex> lock(decodeStatsMutex);
                curDecodedFrames = decodedFrameCount;
                stats.framesDecoded = curDecodedFrames;
                stats.decodeTimeMs = lastDecodeTimeMs;
                stats.videoWidth = lastVideoWidth;
                stats.videoHeight = lastVideoHeight;
                stats.hardwareDecodeActive = lastHardwareDecode;
            }
            stats.hardwareDecoderName = decoder.shortBadgeName();
            const auto nowTp = std::chrono::steady_clock::now();
            const double elapsedSec = std::chrono::duration<double>(nowTp - fpsWindowStart).count();
            if (elapsedSec >= 0.5) {
                smoothedFps = static_cast<double>(curDecodedFrames - fpsFramesAtStart) / elapsedSec;
                fpsFramesAtStart = curDecodedFrames;
                fpsWindowStart = nowTp;
            }
            stats.fps = smoothedFps;
            viewState.connectedGamepads = input.connectedGamepadCount();
            viewState.stats = stats;

            // In Foldable Tabletop split mode, restrict Xbox video strictly to the upper half above the hinge
            const bool splitTabletop =
                isStreaming &&
                config.enableFoldableTabletop &&
                viewState.foldState.posture == FoldPosture::Tabletop &&
                viewState.foldState.hingeTop >= 120 &&
                viewState.foldState.hingeBottom < static_cast<int>(renderer.backbufferHeight()) - 120;
            renderer.setVideoTopHalfHeight(splitTabletop ? static_cast<uint32_t>(viewState.foldState.hingeTop) : 0u);

            renderer.renderFrame(
                config.video,
                [this]() {
                    ui.setAndroidViewport(renderer.backbufferWidth(), renderer.backbufferHeight(), 0.0f);
                    ui.render(config, viewState, callbacks);
                },
                viewState.stats);

            input.setVirtualGamepadState(viewState.virtualGamepadState, viewState.virtualGamepadActive);

            // Event-driven sleep when idle in launcher; immediate wake on new video frame or touch
            if (!isStreaming) {
                std::unique_lock<std::mutex> lock(wakeMutex);
                wakeCv.wait_for(lock, std::chrono::milliseconds(ui.isAnimating() ? 8 : 16), [this]() {
                    return !renderRunning.load() || frameReadyWake.exchange(false, std::memory_order_acq_rel);
                });
            } else {
                std::unique_lock<std::mutex> lock(wakeMutex);
                wakeCv.wait_for(lock, std::chrono::milliseconds(16), [this]() {
                    return !renderRunning.load() || frameReadyWake.exchange(false, std::memory_order_acq_rel);
                });
            }
        }

        // Shutdown EGL/ImGui/MediaCodec cleanly on the EGL owner thread
        decoder.shutdown();
        ui.shutdown();
        renderer.shutdown();
        eglInitialized = false;
    }
};

std::mutex g_appMutex;
std::unique_ptr<AndroidAppContext> g_app;

} // namespace

} // namespace xcited

extern "C" {

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeInit(
    JNIEnv* env,
    jobject thiz,
    jstring jFilesDir,
    jstring jCacheDir,
    jstring jDeviceSeed,
    jstring jDeviceModel,
    jint refreshHz,
    jfloat density) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);

    const std::string filesDir = jstrToUtf8(env, jFilesDir);
    const std::string cacheDir = jstrToUtf8(env, jCacheDir);
    const std::string deviceSeed = jstrToUtf8(env, jDeviceSeed);
    const std::string deviceModel = jstrToUtf8(env, jDeviceModel);

    androidBridgeInit(env, thiz, filesDir, cacheDir, deviceSeed, deviceModel,
                      static_cast<uint32_t>(std::max<jint>(refreshHz, 60)), density);

    if (g_app) {
        return;
    }

    Logger::instance().init(filesDir + "/xcitedstream.log");
    LOG_INFO("App", "XcitedStream Android v" + AutoUpdater::currentVersion() +
                        " (" + AutoUpdater::currentCommit() + ") starting on " + deviceModel + "...");

    auto app = std::make_unique<AndroidAppContext>();
    app->config = ConfigManager::load();
    // Smart first-launch top-tier defaults for OLED phones & foldables
    if (!std::filesystem::exists(ConfigManager::getConfigPath())) {
        app->config.video.resolution = ResolutionTier::Res1080pHQ;
        app->config.video.maxBitrateKbps = 30000;
        app->config.video.upscaler = UpscalerMode::FidelityFXCAS;
        app->config.video.casSharpness = 0.55f;
        app->config.video.theaterAmbientGlow = true;
        app->config.video.forceLowLatencyJitter = true;
        app->config.video.enableRtcpNack = true;
        app->config.input.unorderedInput = true;
        app->config.input.touchControlsMode = TouchControlsMode::Auto;
        app->config.input.touchControlsHaptics = true;
        app->config.enableFoldableTabletop = true;
        app->config.tabletopPreferCompanionWithGamepad = true;
        app->config.autoTuneOnStartup = true;
        app->config.updates.autoCheck = true;
        app->config.updates.autoInstall = true;
        ConfigManager::save(app->config);
    }

    app->input.updateSettings(app->config.input);
    app->auth = std::make_unique<XboxAuth>(filesDir + "/tokens.vault");
    app->wireCallbacks();
    app->startVideoDecodeThread();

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

    if (app->config.updates.autoCheck) {
        app->startUpdateCheckAsync(false);
    }

    app->renderRunning.store(true);
    app->renderThread = std::thread(&AndroidAppContext::runRenderLoop, app.get());
    g_app = std::move(app);
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnSurfaceCreated(
    JNIEnv* env, jobject /*thiz*/, jobject surface, jint width, jint height, jfloat density) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app || !surface) return;

    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return;

    {
        std::lock_guard<std::mutex> sl(g_app->surfaceMutex);
        if (g_app->pendingWindow) {
            ANativeWindow_release(g_app->pendingWindow);
        }
        g_app->pendingWindow = win;
        g_app->pendingWidth = static_cast<uint32_t>(std::max<jint>(width, 1));
        g_app->pendingHeight = static_cast<uint32_t>(std::max<jint>(height, 1));
        g_app->pendingDensity = density;
        g_app->hasPendingSurfaceAttach = true;
    }
    g_app->wakeRenderThread();
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnSurfaceChanged(
    JNIEnv* /*env*/, jobject /*thiz*/, jint width, jint height, jfloat density) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;

    {
        std::lock_guard<std::mutex> sl(g_app->surfaceMutex);
        g_app->pendingWidth = static_cast<uint32_t>(std::max<jint>(width, 1));
        g_app->pendingHeight = static_cast<uint32_t>(std::max<jint>(height, 1));
        g_app->pendingDensity = density;
        g_app->hasPendingSurfaceResize = true;
    }
    g_app->wakeRenderThread();
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnSurfaceDestroyed(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;

    std::unique_lock<std::mutex> sl(g_app->surfaceMutex);
    g_app->hasPendingSurfaceDetach = true;
    g_app->surfaceDetachAck = false;
    g_app->wakeRenderThread();
    g_app->surfaceCv.wait_for(sl, std::chrono::milliseconds(500), [&]() {
        return g_app->surfaceDetachAck || !g_app->renderRunning.load();
    });
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnTouch(
    JNIEnv* /*env*/, jobject /*thiz*/, jfloat x, jfloat y, jboolean down) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;
    {
        std::lock_guard<std::mutex> tl(g_app->touchMutex);
        if (g_app->touchQueue.size() < 64) {
            g_app->touchQueue.push_back(TouchEventItem{x, y, down == JNI_TRUE});
        }
    }
    g_app->wakeRenderThread();
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnMultiTouch(
    JNIEnv* env, jobject /*thiz*/, jintArray jIds, jfloatArray jXs, jfloatArray jYs, jint count) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;

    std::vector<UiManager::TouchPointer> pts;
    const jsize n = std::clamp<jsize>(static_cast<jsize>(count), 0, 10);
    if (n > 0 && jIds && jXs && jYs) {
        jint ids[10]{};
        jfloat xs[10]{};
        jfloat ys[10]{};
        env->GetIntArrayRegion(jIds, 0, n, ids);
        env->GetFloatArrayRegion(jXs, 0, n, xs);
        env->GetFloatArrayRegion(jYs, 0, n, ys);
        pts.reserve(static_cast<size_t>(n));
        for (jsize i = 0; i < n; ++i) {
            pts.push_back(UiManager::TouchPointer{ static_cast<int>(ids[i]), xs[i], ys[i] });
        }
    }
    {
        std::lock_guard<std::mutex> tl(g_app->touchMutex);
        g_app->pendingMultiTouch = std::move(pts);
    }
    g_app->wakeRenderThread();
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnFoldPostureChanged(
    JNIEnv* /*env*/, jobject /*thiz*/,
    jint postureMode, jint hingeLeft, jint hingeTop, jint hingeRight, jint hingeBottom, jboolean isSeparating) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;

    FoldState fs{};
    fs.posture = static_cast<FoldPosture>(std::clamp<jint>(postureMode, 0, 2));
    fs.hingeLeft = static_cast<int>(hingeLeft);
    fs.hingeTop = static_cast<int>(hingeTop);
    fs.hingeRight = static_cast<int>(hingeRight);
    fs.hingeBottom = static_cast<int>(hingeBottom);
    fs.isSeparating = (isSeparating == JNI_TRUE);
    {
        std::lock_guard<std::mutex> tl(g_app->touchMutex);
        g_app->pendingFoldState = fs;
        g_app->hasPendingFoldState = true;
    }
    g_app->wakeRenderThread();
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnKeyEvent(
    JNIEnv* /*env*/, jobject /*thiz*/, jint keyCode, jboolean down) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;
    g_app->input.onKeyEvent(static_cast<int>(keyCode), down == JNI_TRUE);
    g_app->wakeRenderThread();
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnMotionAxes(
    JNIEnv* /*env*/, jobject /*thiz*/,
    jfloat lx, jfloat ly, jfloat rx, jfloat ry, jfloat lt, jfloat rt, jfloat hatX, jfloat hatY) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;
    g_app->input.onMotionAxes(lx, ly, rx, ry, lt, rt, hatX, hatY);
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnControllerPresence(
    JNIEnv* /*env*/, jobject /*thiz*/, jboolean connected) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return;
    g_app->input.onControllerPresence(connected == JNI_TRUE);
    g_app->wakeRenderThread();
}

JNIEXPORT jboolean JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeOnBackPressed(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    using namespace xcited;
    std::lock_guard<std::mutex> lock(g_appMutex);
    if (!g_app) return JNI_FALSE;
    if (g_app->viewState.sessionState == SessionState::Streaming) {
        g_app->toggleDrawerRequested.store(true);
        g_app->wakeRenderThread();
        return JNI_TRUE;
    }
    return JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_skyking83_xcitedstream_NativeBridge_nativeShutdown(
    JNIEnv* /*env*/, jobject /*thiz*/) {
    using namespace xcited;
    std::unique_ptr<AndroidAppContext> app;
    {
        std::lock_guard<std::mutex> lock(g_appMutex);
        app = std::move(g_app);
    }
    if (!app) return;

    LOG_INFO("App", "XcitedStream Android shutting down...");
    app->shuttingDown.store(true);
    app->cancelUpdateDownload.store(true);
    androidSetStreamingPerfMode(false);
    app->session.disconnect();
    app->stopVideoDecodeThread();
    app->audio.shutdown();

    app->renderRunning.store(false);
    app->wakeRenderThread();
    if (app->renderThread.joinable()) app->renderThread.join();
    if (app->authThread.joinable()) app->authThread.join();
    if (app->consolesThread.joinable()) app->consolesThread.join();
    if (app->autoTuneThread.joinable()) app->autoTuneThread.join();
    if (app->updateThread.joinable()) app->updateThread.join();

    ConfigManager::save(app->config);
    app.reset();
    androidBridgeShutdown();
}

} // extern "C"

#endif // __ANDROID__
