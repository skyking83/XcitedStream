#include "auth/xbox_auth.h"
#include "core/logger.h"
#include "core/types.h"
#include "protocol/gssv_client.h"
#include "ui/qr_code.h"

#include "vita_audio.h"
#include "vita_autotuner.h"
#include "vita_decoder.h"
#include "vita_input.h"
#include "vita_net_init.h"
#include "vita_telemetry.h"
#include "vita_thread.h"
#include "vita_updater.h"
#include "vita_webrtc.h"

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <vita2d.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// Leave plenty of contiguous physical main RAM for SceAvcdec PHYCONT frame buffers (~20 MB)
unsigned int _newlib_heap_size_user = 64 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 1 * 1024 * 1024;

using namespace xcited;
using namespace xcited::vita;

namespace {

constexpr float kScreenW = 960.0f;
constexpr float kScreenH = 544.0f;

// Xbox Emerald Fluent Dark Palette (ABGR8888 for vita2d RGBA8 macro)
constexpr unsigned int kColBg          = RGBA8(10, 14, 13, 255);
constexpr unsigned int kColSurface     = RGBA8(20, 27, 24, 255);
constexpr unsigned int kColSurfaceHi   = RGBA8(28, 40, 34, 255);
constexpr unsigned int kColBorder      = RGBA8(44, 62, 53, 255);
constexpr unsigned int kColEmerald     = RGBA8(16, 124, 16, 255);
constexpr unsigned int kColEmeraldGlow = RGBA8(56, 224, 118, 255);
constexpr unsigned int kColText        = RGBA8(242, 248, 244, 255);
constexpr unsigned int kColTextMuted   = RGBA8(152, 174, 162, 255);
constexpr unsigned int kColWarn        = RGBA8(245, 190, 66, 255);
constexpr unsigned int kColErr         = RGBA8(240, 86, 86, 255);
constexpr unsigned int kColOverlayBg   = RGBA8(8, 12, 10, 215);
constexpr unsigned int kColHudBg       = RGBA8(8, 12, 10, 185);
constexpr unsigned int kColWhite       = RGBA8(255, 255, 255, 255);
constexpr unsigned int kColQrDark      = RGBA8(12, 18, 15, 255);

enum class UiTab {
    Consoles = 0,
    Settings = 1,
    Logs = 2,
};

struct AppState {
    AppConfig config;
    VitaPersistedSettings persisted;
    TouchShoulderMode touchMode = TouchShoulderMode::RearTouch4Zone;
    bool audioMuted = false;

    UiTab activeTab = UiTab::Consoles;
    int selectedConsoleIdx = 0;
    int selectedSettingIdx = 0;
    int selectedOverlayIdx = 0;
    int logScrollOffset = 0;

    bool showOverlay = false;

    // Auth UI state
    std::mutex dataMutex;
    bool signedIn = false;
    std::string gamertag;
    bool authBusy = false;
    bool authPollActive = false;
    std::string authStatus;
    DeviceCodeInfo deviceCode{};
    QrMatrix deviceQr{};

    // Console list state
    bool consolesBusy = false;
    std::string consolesStatus;
    std::vector<ConsoleInfo> consoles;

    // Auto-Tune state
    bool autoTuneBusy = false;
    std::string autoTuneSummary = "Press [X] to probe Vita Wi-Fi & tune";

    // Stream state
    bool inStreamView = false;
    std::string activeConsoleName;
    ConsoleInfo activeConsole{};
};

std::atomic<bool> gPowerSuspended{false};
std::atomic<bool> gPowerResumed{false};

int vitaPowerCallback(int /*notifyId*/, int /*notifyCount*/, int powerInfo, void* /*common*/) {
    if (powerInfo & (SCE_POWER_CB_APP_SUSPEND | SCE_POWER_CB_SYSTEM_SUSPEND)) {
        gPowerSuspended.store(true, std::memory_order_release);
    }
    if (powerInfo & (SCE_POWER_CB_APP_RESUME | SCE_POWER_CB_SYSTEM_RESUME)) {
        gPowerResumed.store(true, std::memory_order_release);
    }
    return 0;
}

void boostVitaClocks() {
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
}

#ifndef XCITED_VITA_GIT_SHA
#define XCITED_VITA_GIT_SHA "dev"
#endif

// Crisp vector TrueType typography wrapper (FreeType2 via vita2d_font) with seamless PGF fallback,
// integer pixel snapping, exact vertical box centering, and pixel-accurate ellipsis fitting so
// text is NEVER blurry/chewy and NEVER overflows or overlaps neighboring elements!
class VitaUiFont {
public:
    void init() {
        ttf_ = vita2d_load_font_file("app0:font.ttf");
        if (ttf_) {
            LOG_INFO("VitaUI", "Loaded hinted FreeType TTF font (app0:font.ttf)");
        } else {
            pgf_ = vita2d_load_default_pgf();
            LOG_WARN("VitaUI", "app0:font.ttf missing; falling back to default PGF font");
        }
    }

    void shutdown() {
        if (ttf_) {
            vita2d_free_font(ttf_);
            ttf_ = nullptr;
        }
        if (pgf_) {
            vita2d_free_pgf(pgf_);
            pgf_ = nullptr;
        }
    }

    int measureWidth(unsigned int px, const std::string& text) const {
        if (text.empty()) return 0;
        if (ttf_) return vita2d_font_text_width(ttf_, px, text.c_str());
        if (pgf_) return vita2d_pgf_text_width(pgf_, static_cast<float>(px) / 18.0f, text.c_str());
        return static_cast<int>(text.size() * (px / 2));
    }

    std::string ellipsize(unsigned int px, const std::string& text, int maxW) const {
        if (maxW <= 0 || text.empty()) return {};
        if (measureWidth(px, text) <= maxW) return text;
        const std::string dots = "...";
        const int dotsW = measureWidth(px, dots);
        if (dotsW >= maxW) return dots;
        size_t lo = 0, hi = text.size();
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            if (measureWidth(px, text.substr(0, mid)) + dotsW <= maxW) {
                lo = mid;
            } else {
                hi = mid - 1;
            }
        }
        return text.substr(0, lo) + dots;
    }

    void draw(float x, float y, unsigned int color, unsigned int px, const std::string& text) const {
        if (text.empty()) return;
        const int ix = static_cast<int>(std::lround(x));
        const int iy = static_cast<int>(std::lround(y));
        if (ttf_) {
            vita2d_font_draw_text(ttf_, ix, iy, color, px, text.c_str());
        } else if (pgf_) {
            vita2d_pgf_draw_text(pgf_, ix, iy, color, static_cast<float>(px) / 18.0f, text.c_str());
        }
    }

    void drawFit(float x, float y, float maxW, unsigned int color, unsigned int px, const std::string& text) const {
        draw(x, y, color, px, ellipsize(px, text, static_cast<int>(maxW)));
    }

    void drawRightFit(float rightX, float y, float maxW, unsigned int color, unsigned int px, const std::string& text) const {
        const std::string fitted = ellipsize(px, text, static_cast<int>(maxW));
        const int w = measureWidth(px, fitted);
        draw(rightX - static_cast<float>(w), y, color, px, fitted);
    }

    void drawInBoxLeft(float bx, float by, float bh, float padX, float maxW, unsigned int color, unsigned int px, const std::string& text) const {
        const float baselineY = by + (bh + static_cast<float>(px) * 0.72f) * 0.5f;
        drawFit(bx + padX, baselineY, maxW, color, px, text);
    }

    void drawInBoxCenter(float bx, float by, float bw, float bh, unsigned int color, unsigned int px, const std::string& text) const {
        const std::string fitted = ellipsize(px, text, static_cast<int>(bw - 8.0f));
        const int w = measureWidth(px, fitted);
        const float tx = bx + (bw - static_cast<float>(w)) * 0.5f;
        const float baselineY = by + (bh + static_cast<float>(px) * 0.72f) * 0.5f;
        draw(tx, baselineY, color, px, fitted);
    }

private:
    vita2d_font* ttf_ = nullptr;
    vita2d_pgf* pgf_ = nullptr;
};

void drawBorderedRect(float x, float y, float w, float h, unsigned int fill, unsigned int border, float t = 2.0f) {
    const float ix = std::floor(x);
    const float iy = std::floor(y);
    const float iw = std::floor(w);
    const float ih = std::floor(h);
    vita2d_draw_rectangle(ix, iy, iw, ih, fill);
    vita2d_draw_rectangle(ix, iy, iw, t, border);
    vita2d_draw_rectangle(ix, iy + ih - t, iw, t, border);
    vita2d_draw_rectangle(ix, iy, t, ih, border);
    vita2d_draw_rectangle(ix + iw - t, iy, t, ih, border);
}

void drawQrCode(const QrMatrix& qr, float x, float y, float totalSize) {
    if (!qr.valid()) return;
    const int quiet = 2;
    const float cell = totalSize / static_cast<float>(qr.size + quiet * 2);
    vita2d_draw_rectangle(x, y, totalSize, totalSize, kColWhite);
    for (int my = 0; my < qr.size; ++my) {
        for (int mx = 0; mx < qr.size; ++mx) {
            if (qr.get(mx, my)) {
                vita2d_draw_rectangle(
                    x + (mx + quiet) * cell,
                    y + (my + quiet) * cell,
                    std::ceil(cell),
                    std::ceil(cell),
                    kColQrDark);
            }
        }
    }
}

void drawTopBar(const VitaUiFont& font, const AppState& app, const std::string& ipStr) {
    vita2d_draw_rectangle(0, 0, kScreenW, 54, kColSurface);
    vita2d_draw_rectangle(0, 52, kScreenW, 2, kColBorder);

    // Left brand block (x = 18..204)
    font.drawInBoxLeft(0, 0, 52, 18, 136, kColEmeraldGlow, 20, "XcitedStream");
    drawBorderedRect(156, 16, 44, 22, kColBg, kColBorder, 1.0f);
    font.drawInBoxCenter(156, 16, 44, 22, kColTextMuted, 11, "VITA");

    // Center segmented tabs (x = 222..618, strictly separated from right status lane!)
    if (app.signedIn) {
        const char* tabs[3] = {"Consoles", "Settings", "Logs"};
        font.drawInBoxCenter(218, 11, 28, 32, kColTextMuted, 13, "[L]");
        float tx = 250.0f;
        constexpr float kTabW = 108.0f;
        for (int i = 0; i < 3; ++i) {
            const bool active = (static_cast<int>(app.activeTab) == i);
            drawBorderedRect(tx, 10, kTabW, 34, active ? kColSurfaceHi : kColBg,
                             active ? kColEmeraldGlow : kColBorder, active ? 2.0f : 1.0f);
            if (active) {
                vita2d_draw_rectangle(tx + 2.0f, 41.0f, kTabW - 4.0f, 3.0f, kColEmeraldGlow);
            }
            font.drawInBoxCenter(tx, 10, kTabW, 32, active ? kColWhite : kColTextMuted, 15, tabs[i]);
            tx += kTabW + 8.0f;
        }
        font.drawInBoxCenter(tx, 11, 28, 32, kColTextMuted, 13, "[R]");
    }

    // Right status lane (x = 640..942, 302 px clear width — guaranteed >= 20 px gap from [R]!)
    const int rssi = getWifiRssiPercent();
    const std::string netStr = ipStr.empty()
                                   ? "Wi-Fi Offline"
                                   : (rssi >= 0 ? (ipStr + " (" + std::to_string(rssi) + "%)") : ipStr);
    const std::string rightInfo = app.signedIn && !app.gamertag.empty()
                                      ? (app.gamertag + "  |  " + netStr)
                                      : ("Wi-Fi  |  " + netStr);
    font.drawRightFit(kScreenW - 18.0f, 32.0f, 302.0f, ipStr.empty() ? kColWarn : kColTextMuted, 13, rightInfo);
}

void drawBottomBar(const VitaUiFont& font, const char* hints) {
    vita2d_draw_rectangle(0, kScreenH - 36, kScreenW, 36, kColSurface);
    vita2d_draw_rectangle(0, kScreenH - 36, kScreenW, 2, kColBorder);
    font.drawInBoxLeft(0, kScreenH - 34, 34, 20, 770, kColTextMuted, 14, hints);
    font.drawRightFit(kScreenW - 18.0f, kScreenH - 12.0f, 140.0f, kColEmeraldGlow, 13,
                      std::string("Build ") + XCITED_VITA_GIT_SHA);
}

} // namespace

int main(int, char**) {
    // Boost PS Vita clocks to 444 MHz CPU / 222 MHz GPU for buttery-smooth 720p60 decoding & UI
    boostVitaClocks();

    const SceUID powerCbId = sceKernelCreateCallback("XcitedPowerCb", 0, vitaPowerCallback, nullptr);
    if (powerCbId >= 0) {
        scePowerRegisterCallback(powerCbId);
    }

    ensureDataDir();
    Logger::instance().init("ux0:data/XcitedStream/xcited_vita.log");
    LOG_INFO("VitaApp", "XcitedStream PS Vita (Funsies Edition) booting...");

    initNetwork();

    vita2d_init();
    vita2d_set_clear_color(kColBg);
    VitaUiFont font;
    font.init();

    VitaInput input;
    input.init();

    AppState app;
    loadVitaSettings(app.persisted);
    auto syncConfigFromPersisted = [&]() {
        app.config.video.resolution = ResolutionTier::Res720p;
        app.config.video.maxBitrateKbps = app.persisted.maxBitrateKbps;
        app.config.video.jitterBufferMaxFrames = app.persisted.jitterBufferMaxFrames;
        app.config.video.enableRtcpNack = app.persisted.enableRtcpNack;
        app.config.video.forceLowLatencyJitter = true;
        app.config.audio.volume = app.persisted.audioVolume;
        app.config.showPerfHud = app.persisted.showPerfHud;
        app.touchMode = app.persisted.touchMode;
    };
    syncConfigFromPersisted();

    XboxAuth auth("ux0:data/XcitedStream/tokens.vault");
    GssvClient gssv;
    VitaHardwareDecoder decoder;
    VitaAudio audio;
    VitaWebRtcSession session;
    VitaSelfUpdater updater;
    VitaTelemetryServer telemetry;
    telemetry.start(9876);

    std::atomic<bool> quit{false};
    VitaThread authThread;
    VitaThread consolesThread;
    VitaThread autoTuneThread;

    auto joinThread = [](VitaThread& t) {
        if (t.joinable()) t.join();
    };

    auto runAutoTuneAsync = [&]() {
        {
            std::lock_guard<std::mutex> lock(app.dataMutex);
            if (app.autoTuneBusy) return;
            app.autoTuneBusy = true;
            app.autoTuneSummary = "Probing Vita Wi-Fi RSSI & latency...";
        }
        autoTuneThread.start("XcitedTune", [&]() {
            VitaPersistedSettings sCopy;
            {
                std::lock_guard<std::mutex> lock(app.dataMutex);
                sCopy = app.persisted;
            }
            const VitaAutoTuneResult res = runVitaAutoTune(sCopy);
            std::lock_guard<std::mutex> lock(app.dataMutex);
            app.persisted = sCopy;
            syncConfigFromPersisted();
            session.setTargetBitrateKbps(app.config.video.maxBitrateKbps);
            app.autoTuneSummary = res.summary;
            app.autoTuneBusy = false;
        }, 256 * 1024);
    };

    // Auto-run Vita Auto-Tuner once on first launch + check for OTA updates silently on startup
    if (!app.persisted.autoTunedOnce) {
        runAutoTuneAsync();
    } else {
        app.autoTuneSummary = "Tuned: " + std::to_string(app.persisted.maxBitrateKbps / 1000u) +
                              " Mbps, " + std::to_string(app.persisted.jitterBufferMaxFrames) + "f jitter (Press [X] to re-run)";
    }
    if (app.persisted.autoCheckUpdates) {
        updater.checkForUpdateAsync();
    }

    auto refreshConsolesAsync = [&]() {
        {
            std::lock_guard<std::mutex> lock(app.dataMutex);
            if (app.consolesBusy) return;
            app.consolesBusy = true;
            app.consolesStatus = "Searching for Xbox consoles...";
        }
        consolesThread.start("XcitedConsoles", [&]() {
            std::vector<ConsoleInfo> list;
            std::string err;
            VideoSettings vs = app.config.video;
            bool ok = false;
            if (auth.state().xHomeToken.valid()) {
                ok = gssv.listConsoles(auth.state().xHomeToken, vs, list, err);
            }
            if (!ok) {
                // Auto-refresh token transparently if cached token expired
                std::string authErr;
                if (auth.trySilentSignIn(authErr) && auth.state().xHomeToken.valid()) {
                    err.clear();
                    ok = gssv.listConsoles(auth.state().xHomeToken, vs, list, err);
                } else if (!authErr.empty()) {
                    err = authErr;
                }
            }
            std::lock_guard<std::mutex> lock(app.dataMutex);
            app.consolesBusy = false;
            if (ok) {
                app.consoles = std::move(list);
                app.gamertag = auth.state().gamertag;
                app.signedIn = auth.state().signedIn;
                app.consolesStatus = app.consoles.empty()
                                         ? "No Remote Play consoles found. Enable Remote Play in Xbox Settings."
                                         : ("Found " + std::to_string(app.consoles.size()) + " console(s)");
                if (app.selectedConsoleIdx >= static_cast<int>(app.consoles.size())) {
                    app.selectedConsoleIdx = 0;
                }
            } else {
                app.consolesStatus = "Error: " + (err.empty() ? "Could not load consoles" : err);
            }
        });
    };

    auto startDeviceSignInAsync = [&]() {
        {
            std::lock_guard<std::mutex> lock(app.dataMutex);
            if (app.authBusy) return;
            app.authBusy = true;
            app.authPollActive = false;
            app.authStatus = "Requesting Microsoft device sign-in code...";
            app.deviceCode = {};
            app.deviceQr = {};
        }
        authThread.start("XcitedAuth", [&]() {
            DeviceCodeInfo info;
            std::string err;
            if (!auth.startDeviceCodeFlow(info, err)) {
                std::lock_guard<std::mutex> lock(app.dataMutex);
                app.authBusy = false;
                app.authStatus = "Sign-in request failed: " + err;
                return;
            }
            QrMatrix qr = QrCode::encode(info.verificationUri.empty()
                                             ? "https://www.microsoft.com/link"
                                             : info.verificationUri);
            {
                std::lock_guard<std::mutex> lock(app.dataMutex);
                app.deviceCode = info;
                app.deviceQr = qr;
                app.authPollActive = true;
                app.authStatus = "Scan QR or visit link on phone/PC and enter code";
            }

            const int pollSec = std::max(info.intervalSec, 3);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(info.expiresIn);
            while (!quit.load() && std::chrono::steady_clock::now() < deadline) {
                for (int s = 0; s < pollSec * 4 && !quit.load(); ++s) {
                    sceKernelDelayThread(250 * 1000);
                }
                if (quit.load()) break;

                std::string pollErr;
                const int res = auth.pollDeviceCodeOnce(info.deviceCode, pollErr);
                if (res == 1) {
                    {
                        std::lock_guard<std::mutex> lock(app.dataMutex);
                        app.authBusy = false;
                        app.authPollActive = false;
                        app.signedIn = true;
                        app.gamertag = auth.state().gamertag;
                        app.authStatus = "Signed in as " + app.gamertag;
                    }
                    refreshConsolesAsync();
                    return;
                } else if (res < 0) {
                    std::lock_guard<std::mutex> lock(app.dataMutex);
                    app.authBusy = false;
                    app.authPollActive = false;
                    app.authStatus = "Sign-in error: " + pollErr;
                    return;
                }
            }

            std::lock_guard<std::mutex> lock(app.dataMutex);
            app.authBusy = false;
            app.authPollActive = false;
            app.authStatus = "Device code expired. Press [X] to try again.";
        });
    };

    // Instant (<5ms) cached vault restore on startup!
    if (auth.restoreCachedSession()) {
        app.signedIn = true;
        app.gamertag = auth.state().gamertag;
        LOG_INFO("VitaApp", "Restored cached Xbox session instantly for " + app.gamertag);
        refreshConsolesAsync();
    } else if (auth.hasSavedCredentials()) {
        app.authBusy = true;
        app.authStatus = "Restoring saved Xbox login...";
        authThread.start("XcitedSilentAuth", [&]() {
            std::string err;
            const bool ok = auth.trySilentSignIn(err);
            {
                std::lock_guard<std::mutex> lock(app.dataMutex);
                app.authBusy = false;
                app.signedIn = ok;
                app.gamertag = auth.state().gamertag;
                app.authStatus = ok ? "Signed in!" : ("Saved login expired: " + err);
            }
            if (ok) refreshConsolesAsync();
        });
    } else {
        app.authStatus = "Press [X] to sign in with Microsoft / Xbox";
    }

    // Wire up streaming callbacks
    std::mutex gpMutex;
    GamepadState latestGamepad{};

    session.setVideoFrameCallback([&](const uint8_t* annexB, size_t size, bool isKeyframe) {
        decoder.enqueueAccessUnit(annexB, size, isKeyframe);
    });
    decoder.setBacklogKeyframeCallback([&]() {
        session.requestKeyframe(true);
    });
    session.setAudioPacketCallback([&](const uint8_t* opus, size_t size) {
        audio.pushOpusPacket(opus, size);
    });
    session.setGamepadProvider([&]() {
        std::lock_guard<std::mutex> lock(gpMutex);
        return latestGamepad;
    });

    auto startStreamToConsole = [&](const ConsoleInfo& c) {
        LOG_INFO("VitaApp", "Launching stream to " + c.deviceName + " (" + c.serverId + ")");
        if (!decoder.init(1280, 720)) {
            LOG_ERROR("VitaApp", "Hardware H.264 decoder failed to initialize");
            return;
        }
        audio.setVolume(app.config.audio.volume);
        audio.setMuted(app.audioMuted);
        audio.start();

        app.activeConsoleName = c.deviceName;
        app.activeConsole = c;
        app.inStreamView = true;
        app.showOverlay = false;
        app.selectedOverlayIdx = 0;

        session.startRemotePlay(&auth, c.serverId, app.config);
    };

    auto stopActiveStream = [&](bool skipRemoteStop = false) {
        session.stop(skipRemoteStop);
        audio.stop();
        decoder.shutdown();
        app.inStreamView = false;
        app.showOverlay = false;
    };

    // FPS counter for Perf HUD & 1 Hz live LAN telemetry sampler
    const auto appBootTp = std::chrono::steady_clock::now();
    uint64_t lastHudFrames = 0;
    double hudFps = 0.0;
    auto lastHudTick = appBootTp;

    uint64_t lastTelemDecFrames = 0;
    uint64_t lastTelemDrops = 0;
    uint32_t hudDropsPerSec = 0;
    uint32_t renderFramesWindow = 0;
    double renderMaxGapMs = 0.0;
    auto lastRenderTp = appBootTp;
    auto lastTelemTick = appBootTp;

    // Main 60 FPS UI & Streaming Render Loop
    while (!quit.load()) {
        sceKernelCheckCallback();
        input.poll(app.touchMode, app.config.input.leftStickDeadzone);
        const VitaButtonEdges& btn = input.pressed();

        // Clean suspend teardown (before standby) and single resume recovery (after wake)
        const auto loopNowTp = std::chrono::steady_clock::now();
        const double loopJumpMs = std::chrono::duration<double, std::milli>(loopNowTp - lastRenderTp).count();
        const bool didSuspend = gPowerSuspended.exchange(false, std::memory_order_acq_rel);
        const bool didResume = gPowerResumed.exchange(false, std::memory_order_acq_rel) || (loopJumpMs > 2500.0);
        if (didSuspend || didResume) {
            if (app.inStreamView) {
                stopActiveStream(true); // Instant non-blocking teardown (Wi-Fi sockets die across standby)
                std::lock_guard<std::mutex> lock(app.dataMutex);
                app.consolesStatus = "Resumed from sleep — press [X] to reconnect";
            }
            if (didResume) {
                LOG_INFO("VitaApp", "Resume from sleep detected (gap=" + std::to_string(static_cast<int>(loopJumpMs)) + "ms); recovering clocks & telemetry");
                boostVitaClocks();
                telemetry.restart();
            }
            lastRenderTp = std::chrono::steady_clock::now();
            lastHudTick = lastRenderTp;
            lastTelemTick = lastRenderTp;
            lastHudFrames = 0;
            lastTelemDecFrames = 0;
            lastTelemDrops = 0;
            hudDropsPerSec = 0;
            continue;
        }

        // Update latest gamepad state for the 60 Hz WebRTC input loop
        {
            std::lock_guard<std::mutex> lock(gpMutex);
            latestGamepad = (app.inStreamView && !app.showOverlay) ? input.gamepad() : GamepadState{};
            latestGamepad.connected = true;
        }

        // Prevent Vita auto-sleep during active stream
        if (app.inStreamView) {
            sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
        }

        // Handle inputs
        if (app.inStreamView) {
            const SessionState st = session.state();
            if (btn.toggleOverlay) {
                app.showOverlay = !app.showOverlay;
                app.selectedOverlayIdx = 0;
            }
            if (btn.xboxGuide) {
                session.sendGuideButtonPulse();
            }
            if (btn.togglePerfHud) {
                app.config.showPerfHud = !app.config.showPerfHud;
            }

            if (st == SessionState::Error || st == SessionState::Disconnected) {
                if (btn.cross && !app.activeConsole.serverId.empty()) {
                    const ConsoleInfo reconnectTarget = app.activeConsole;
                    stopActiveStream(true);
                    startStreamToConsole(reconnectTarget);
                } else if (btn.circle) {
                    stopActiveStream(true);
                }
            } else if (!app.showOverlay && decoder.framesDecoded() == 0 && btn.circle) {
                // Allow backing out cleanly with [O] if still connecting / waiting for first video frame
                stopActiveStream();
            } else if (app.showOverlay) {
                constexpr int kOverlayCount = 7;
                if (btn.up) app.selectedOverlayIdx = (app.selectedOverlayIdx + kOverlayCount - 1) % kOverlayCount;
                if (btn.down) app.selectedOverlayIdx = (app.selectedOverlayIdx + 1) % kOverlayCount;
                if (btn.circle) app.showOverlay = false;
                if (btn.cross) {
                    switch (app.selectedOverlayIdx) {
                    case 0: app.showOverlay = false; break;
                    case 1: session.sendGuideButtonPulse(); app.showOverlay = false; break;
                    case 2: session.requestKeyframe(true); app.showOverlay = false; break;
                    case 3:
                        app.touchMode = (app.touchMode == TouchShoulderMode::RearTouch4Zone)
                                            ? TouchShoulderMode::FrontCorners4Zone
                                            : TouchShoulderMode::RearTouch4Zone;
                        break;
                    case 4:
                        app.audioMuted = !app.audioMuted;
                        audio.setMuted(app.audioMuted);
                        break;
                    case 5:
                        app.config.showPerfHud = !app.config.showPerfHud;
                        break;
                    case 6:
                        stopActiveStream();
                        break;
                    }
                }
            }
        } else {
            // Dashboard / Sign-In UI navigation
            bool isSignedIn = false;
            {
                std::lock_guard<std::mutex> lock(app.dataMutex);
                isSignedIn = app.signedIn;
            }

            // Global 1-button OTA update trigger from any dashboard screen when update is ready
            const VitaUpdateStatus updNow = updater.status();
            if (btn.triangle && updNow.updateAvailable && !updNow.installing) {
                updater.installUpdateAsync();
            }

            if (!isSignedIn) {
                if (btn.cross) {
                    startDeviceSignInAsync();
                }
            } else {
                if (btn.l1) {
                    int t = (static_cast<int>(app.activeTab) + 2) % 3;
                    app.activeTab = static_cast<UiTab>(t);
                }
                if (btn.r1) {
                    int t = (static_cast<int>(app.activeTab) + 1) % 3;
                    app.activeTab = static_cast<UiTab>(t);
                }

                if (app.activeTab == UiTab::Consoles) {
                    std::vector<ConsoleInfo> copy;
                    {
                        std::lock_guard<std::mutex> lock(app.dataMutex);
                        copy = app.consoles;
                    }
                    if (!copy.empty()) {
                        if (btn.up) app.selectedConsoleIdx = (app.selectedConsoleIdx + static_cast<int>(copy.size()) - 1) % static_cast<int>(copy.size());
                        if (btn.down) app.selectedConsoleIdx = (app.selectedConsoleIdx + 1) % static_cast<int>(copy.size());
                        if (btn.cross && app.selectedConsoleIdx >= 0 && app.selectedConsoleIdx < static_cast<int>(copy.size())) {
                            startStreamToConsole(copy[app.selectedConsoleIdx]);
                        }
                    }
                    if (btn.square) {
                        refreshConsolesAsync();
                    }
                } else if (app.activeTab == UiTab::Settings) {
                    constexpr int kSetCount = 7;
                    if (btn.up) app.selectedSettingIdx = (app.selectedSettingIdx + kSetCount - 1) % kSetCount;
                    if (btn.down) app.selectedSettingIdx = (app.selectedSettingIdx + 1) % kSetCount;

                    bool settingsDirty = false;
                    if (app.selectedSettingIdx == 0) {
                        if (btn.cross) runAutoTuneAsync();
                    } else if (app.selectedSettingIdx == 1) {
                        if (btn.left && app.persisted.maxBitrateKbps > 3000) { app.persisted.maxBitrateKbps -= 1000; settingsDirty = true; }
                        if (btn.right && app.persisted.maxBitrateKbps < 15000) { app.persisted.maxBitrateKbps += 1000; settingsDirty = true; }
                    } else if (app.selectedSettingIdx == 2) {
                        if (btn.left && app.persisted.jitterBufferMaxFrames > 1) { app.persisted.jitterBufferMaxFrames--; settingsDirty = true; }
                        if (btn.right && app.persisted.jitterBufferMaxFrames < 3) { app.persisted.jitterBufferMaxFrames++; settingsDirty = true; }
                    } else if (app.selectedSettingIdx == 3) {
                        if (btn.left || btn.right || btn.cross) {
                            app.persisted.touchMode = (app.persisted.touchMode == TouchShoulderMode::RearTouch4Zone)
                                                          ? TouchShoulderMode::FrontCorners4Zone
                                                          : TouchShoulderMode::RearTouch4Zone;
                            settingsDirty = true;
                        }
                    } else if (app.selectedSettingIdx == 4) {
                        if (btn.left) { app.persisted.audioVolume = std::max(0.0f, app.persisted.audioVolume - 0.1f); settingsDirty = true; }
                        if (btn.right) { app.persisted.audioVolume = std::min(1.0f, app.persisted.audioVolume + 0.1f); settingsDirty = true; }
                    } else if (app.selectedSettingIdx == 5) {
                        if (btn.left || btn.right || btn.cross) { app.persisted.showPerfHud = !app.persisted.showPerfHud; settingsDirty = true; }
                    } else if (app.selectedSettingIdx == 6) {
                        if (btn.cross) {
                            if (updNow.updateAvailable && !updNow.installing) {
                                updater.installUpdateAsync();
                            } else if (!updNow.checking && !updNow.installing) {
                                updater.checkForUpdateAsync();
                            }
                        }
                        if (btn.square) {
                            auth.signOut();
                            std::lock_guard<std::mutex> lock(app.dataMutex);
                            app.signedIn = false;
                            app.gamertag.clear();
                            app.consoles.clear();
                            app.authStatus = "Signed out. Press [X] to sign in again.";
                        }
                    }
                    if (settingsDirty) {
                        std::lock_guard<std::mutex> lock(app.dataMutex);
                        syncConfigFromPersisted();
                        session.setTargetBitrateKbps(app.config.video.maxBitrateKbps);
                        saveVitaSettings(app.persisted);
                    }
                } else if (app.activeTab == UiTab::Logs) {
                    if (btn.up) app.logScrollOffset = std::max(0, app.logScrollOffset + 1);
                    if (btn.down) app.logScrollOffset = std::max(0, app.logScrollOffset - 1);
                    if (btn.square) Logger::instance().clear();
                }
            }
        }

        // Update Perf HUD FPS (2 Hz) & live LAN telemetry snapshot (1 Hz)
        const auto nowTp = std::chrono::steady_clock::now();
        const double frameGapMs = std::chrono::duration<double, std::milli>(nowTp - lastRenderTp).count();
        lastRenderTp = nowTp;
        renderFramesWindow++;
        if (frameGapMs > renderMaxGapMs) renderMaxGapMs = frameGapMs;

        const double hudElapsed = std::chrono::duration<double>(nowTp - lastHudTick).count();
        if (hudElapsed >= 0.5) {
            const uint64_t f = decoder.framesDecoded();
            hudFps = (f >= lastHudFrames) ? (static_cast<double>(f - lastHudFrames) / hudElapsed) : 0.0;
            lastHudFrames = f;
            lastHudTick = nowTp;
        }

        const double telemElapsed = std::chrono::duration<double>(nowTp - lastTelemTick).count();
        if (telemElapsed >= 1.0) {
            const uint64_t curDec = decoder.framesDecoded();
            const uint64_t deltaDec = (curDec >= lastTelemDecFrames) ? (curDec - lastTelemDecFrames) : 0;
            const VitaWebRtcSession::LiveDiagnostics diag = session.getDiagnostics(true);

            VitaTelemetrySample sample{};
            sample.uptimeSec = std::chrono::duration<double>(nowTp - appBootTp).count();
            sample.inStream = app.inStreamView;
            sample.consoleName = app.activeConsoleName;
            sample.sessionState = session.statusText();
            sample.wifiRssi = getWifiRssiPercent();

            sample.width = decoder.decodedWidth();
            sample.height = decoder.decodedHeight();
            sample.decodeFps = static_cast<double>(deltaDec) / telemElapsed;
            sample.renderFps = static_cast<double>(renderFramesWindow) / telemElapsed;
            sample.renderMaxGapMs = renderMaxGapMs;
            sample.decLastMs = decoder.lastDecodeMs();
            sample.decAvgMs = decoder.avgDecodeMs();
            sample.decMaxMs = decoder.takeMaxDecodeMs();
            sample.frameArrivalMaxGapMs = diag.rtp.maxFrameGapMs;
            sample.queueDepth = decoder.queueDepth();
            sample.queueDrops = decoder.framesDroppedQueue();
            sample.framesDecoded = curDec;
            sample.framesPublished = decoder.framesPublished();
            sample.framesAssembled = diag.rtp.framesAssembled;
            sample.framesDropped = diag.rtp.framesDropped;
            sample.gapDrops = diag.rtp.gapDrops;
            sample.awaitingIdrDrops = diag.rtp.awaitingIdrDrops;
            sample.awaitingKeyframe = diag.rtp.awaitingKeyframe;

            sample.bitrateMbps = diag.bitrateMbps;
            sample.targetKbps = diag.targetKbps;
            sample.rembMbps = diag.rembMbps;
            sample.packetsRx = diag.rtp.packetsReceived;
            sample.packetsLost = diag.rtp.packetsLost;
            sample.loss1sPct = diag.loss1sPct;
            sample.jitterMs = diag.rtp.jitterMs;
            sample.nacksSent = diag.nacksSent;
            sample.nacksRecovered = diag.rtp.nacksRecovered;
            sample.idrRequests = diag.idrRequests;
            sample.maxUdpGapMs = diag.maxUdpGapMs;
            sample.maxUdpBurst = diag.maxUdpBurst;
            sample.iceType = diag.iceType;

            sample.audioBufMs = audio.bufferedMs();
            sample.audioUnderruns = audio.underruns();
            sample.audioPackets = audio.packetsDecoded();

            telemetry.recordSample(sample);

            const uint64_t curDrops = diag.rtp.framesDropped;
            hudDropsPerSec = (curDrops >= lastTelemDrops) ? static_cast<uint32_t>(curDrops - lastTelemDrops) : 0u;
            lastTelemDrops = curDrops;
            lastTelemDecFrames = curDec;
            renderFramesWindow = 0;
            renderMaxGapMs = 0.0;
            lastTelemTick = nowTp;
        }

        // =====================================================================
        // Render Frame (vita2d 960x544 @ 60 Hz)
        // =====================================================================
        vita2d_start_drawing();
        // Skip clearing 2.09 MB framebuffer when fullscreen opaque Xbox video covers 100% of screen!
        if (!app.inStreamView || !decoder.hasFrame()) {
            vita2d_clear_screen();
        }

        if (app.inStreamView) {
            const bool drewVideo = decoder.drawLatestFrame(0.0f, 0.0f, kScreenW, kScreenH);
            const SessionState st = session.state();

            if (!drewVideo || st == SessionState::Error || st == SessionState::Disconnected) {
                if (drewVideo) {
                    vita2d_draw_rectangle(0, 0, kScreenW, kScreenH, kColOverlayBg);
                }
                // Connecting / Disconnected / Error modal card (always visible even over a frozen last frame!)
                drawBorderedRect(160, 162, 640, 216, kColSurface,
                                 (st == SessionState::Error) ? kColErr : kColEmeraldGlow, 2.0f);
                const char* title = (st == SessionState::Error) ? "Stream Error"
                                  : (st == SessionState::Disconnected) ? "Stream Disconnected"
                                  : "Connecting to Xbox";
                font.drawFit(192, 212, 576, kColWhite, 22, std::string(title) + "  -  " + app.activeConsoleName);
                const std::string statusMsg = session.statusText();
                font.drawFit(192, 256, 576,
                             (st == SessionState::Error) ? kColErr : kColEmeraldGlow,
                             16, statusMsg);
                vita2d_draw_rectangle(192, 294, 576, 1, kColBorder);
                if (st == SessionState::Error || st == SessionState::Disconnected) {
                    font.drawFit(192, 336, 576, kColText, 16, "[X] Reconnect   |   [O] Return to Consoles");
                } else {
                    font.drawFit(192, 336, 576, kColTextMuted, 15,
                                 "[O] Cancel   |   SELECT + START: Menu   |   SELECT + L: Guide");
                }
            }

            // Ultra-compact emerald Perf HUD pill (crisp 13px vector TTF, minimal game obstruction)
            if (app.config.showPerfHud && drewVideo) {
                const StreamStats stats = session.getStats();
                char hud[180];
                std::snprintf(hud, sizeof(hud),
                              "%up %.0fFPS | %.1fM (R%u) | %.1fms | Q%u | N%llu | D%u/s (%llu)",
                              decoder.decodedHeight(),
                              hudFps, stats.bitrateMbps,
                              stats.rembMbps > 0 ? stats.rembMbps : (app.config.video.maxBitrateKbps / 1000u),
                              decoder.lastDecodeMs(),
                              decoder.queueDepth(),
                              static_cast<unsigned long long>(stats.nacksSent),
                              hudDropsPerSec,
                              static_cast<unsigned long long>(stats.framesDropped));
                const float pillW = static_cast<float>(font.measureWidth(13, hud)) + 20.0f;
                drawBorderedRect(12, 10, pillW, 24, kColHudBg, kColEmeraldGlow, 1.0f);
                font.drawInBoxLeft(12, 10, 24, 10, pillW - 16.0f, kColText, 13, hud);
            }

            // Subtle touch shoulder feedback badges when touching L2/R2/L3/R3
            if (drewVideo && !app.showOverlay) {
                if (input.touchL2()) { drawBorderedRect(14, 46, 44, 24, kColHudBg, kColEmeraldGlow, 1.0f); font.drawInBoxCenter(14, 46, 44, 24, kColEmeraldGlow, 13, "LT"); }
                if (input.touchR2()) { drawBorderedRect(kScreenW - 58, 46, 44, 24, kColHudBg, kColEmeraldGlow, 1.0f); font.drawInBoxCenter(kScreenW - 58, 46, 44, 24, kColEmeraldGlow, 13, "RT"); }
                if (input.touchL3()) { drawBorderedRect(14, kScreenH - 36, 44, 24, kColHudBg, kColEmeraldGlow, 1.0f); font.drawInBoxCenter(14, kScreenH - 36, 44, 24, kColEmeraldGlow, 13, "LS"); }
                if (input.touchR3()) { drawBorderedRect(kScreenW - 58, kScreenH - 36, 44, 24, kColHudBg, kColEmeraldGlow, 1.0f); font.drawInBoxCenter(kScreenW - 58, kScreenH - 36, 44, 24, kColEmeraldGlow, 13, "RS"); }
            }

            // In-Stream Quick Overlay (SELECT + START)
            if (app.showOverlay) {
                vita2d_draw_rectangle(0, 0, kScreenW, kScreenH, kColOverlayBg);
                drawBorderedRect(250, 62, 460, 420, kColSurface, kColEmeraldGlow, 2.0f);
                font.drawFit(278, 104, 404, kColEmeraldGlow, 21, "XcitedStream Overlay");
                font.drawFit(278, 128, 404, kColTextMuted, 14, "Streaming: " + app.activeConsoleName);
                vita2d_draw_rectangle(278, 140, 404, 1, kColBorder);

                const std::string touchLbl = std::string("Touch Triggers: ") +
                                             (app.touchMode == TouchShoulderMode::RearTouch4Zone ? "Rear Touchpad" : "Front Corners");
                const std::string muteLbl = std::string("Audio: ") + (app.audioMuted ? "Muted" : "On");
                const std::string hudLbl  = std::string("Perf HUD: ") + (app.config.showPerfHud ? "Visible" : "Hidden");

                const char* items[7] = {
                    "Resume Stream",
                    "Send Xbox Guide Button",
                    "Force Video Keyframe (IDR)",
                    touchLbl.c_str(),
                    muteLbl.c_str(),
                    hudLbl.c_str(),
                    "Disconnect Stream",
                };

                for (int i = 0; i < 7; ++i) {
                    const float iy = 154.0f + i * 44.0f;
                    const bool sel = (app.selectedOverlayIdx == i);
                    const unsigned int fill = sel ? (i == 6 ? kColErr : kColEmerald) : kColBg;
                    const unsigned int brd  = sel ? kColWhite : kColBorder;
                    drawBorderedRect(278, iy, 404, 36, fill, brd, sel ? 2.0f : 1.0f);
                    font.drawInBoxLeft(278, iy, 36, 16, 372, sel ? kColWhite : kColText, 16, items[i]);
                }
            }
        } else {
            // Copy thread-shared UI snapshot
            bool signedIn = false, authBusy = false, authPoll = false, consolesBusy = false;
            std::string authStatus, consolesStatus;
            DeviceCodeInfo dcInfo;
            QrMatrix qrCopy;
            std::vector<ConsoleInfo> consolesCopy;
            {
                std::lock_guard<std::mutex> lock(app.dataMutex);
                signedIn = app.signedIn;
                authBusy = app.authBusy;
                authPoll = app.authPollActive;
                authStatus = app.authStatus;
                dcInfo = app.deviceCode;
                qrCopy = app.deviceQr;
                consolesBusy = app.consolesBusy;
                consolesStatus = app.consolesStatus;
                consolesCopy = app.consoles;
            }

            drawTopBar(font, app, getLocalIpv4());

            // Global glowing OTA Self-Update Banner whenever an update is available or installing
            const VitaUpdateStatus upd = updater.status();
            const bool showUpdBanner = upd.updateAvailable || upd.installing || upd.readyToReboot;
            const float contentTop = showUpdBanner ? 98.0f : 64.0f;
            const float contentBottom = kScreenH - 44.0f; // 500.0 (8 px above 36 px bottom bar)
            if (showUpdBanner) {
                drawBorderedRect(24, 60, 912, 30, kColEmerald, kColEmeraldGlow, 1.5f);
                if (upd.installing) {
                    const float barW = 906.0f * (upd.downloadPct / 100.0f);
                    vita2d_draw_rectangle(27, 63, barW, 24, RGBA8(46, 200, 102, 120));
                    font.drawInBoxLeft(24, 60, 30, 14, 884, kColWhite, 14, upd.message);
                } else if (upd.readyToReboot) {
                    font.drawInBoxLeft(24, 60, 30, 14, 884, kColWhite, 14, upd.message);
                } else {
                    const std::string btxt = upd.message + "   Press [Triangle] to download & install!";
                    font.drawInBoxLeft(24, 60, 30, 14, 884, kColWhite, 14, btxt);
                }
            }

            if (!signedIn) {
                // Microsoft OAuth Device Code + Scannable QR Screen (honors contentTop — zero overlap!)
                const float cardY = contentTop + 10.0f;
                const float cardH = contentBottom - cardY - 8.0f;
                drawBorderedRect(48, cardY, 864, cardH, kColSurface, kColBorder, 2.0f);

                if (authPoll && !dcInfo.userCode.empty()) {
                    const float qrSize = std::min(230.0f, cardH - 80.0f);
                    drawQrCode(qrCopy, 84, cardY + 34.0f, qrSize);
                    font.drawFit(84, cardY + 34.0f + qrSize + 24.0f, qrSize + 20.0f, kColTextMuted, 14, "Scan with your phone");

                    const float rx = 84.0f + qrSize + 44.0f;
                    const float rw = 912.0f - rx - 24.0f;
                    font.drawFit(rx, cardY + 54.0f, rw, kColEmeraldGlow, 24, "Sign in to Xbox Live");
                    font.drawFit(rx, cardY + 96.0f, rw, kColText, 16, "1. Open on your phone or PC:");
                    font.drawFit(rx, cardY + 124.0f, rw, kColEmeraldGlow, 17,
                                 dcInfo.verificationUri.empty() ? "https://www.microsoft.com/link"
                                                                : dcInfo.verificationUri);
                    font.drawFit(rx, cardY + 166.0f, rw, kColText, 16, "2. Enter this code:");
                    drawBorderedRect(rx, cardY + 180.0f, 300.0f, 58.0f, kColBg, kColEmeraldGlow, 2.0f);
                    font.drawInBoxCenter(rx, cardY + 180.0f, 300.0f, 58.0f, kColWhite, 28, dcInfo.userCode);
                    font.drawFit(rx, cardY + 266.0f, rw, kColTextMuted, 14, "Waiting for sign-in confirmation...");
                } else {
                    font.drawFit(96, cardY + 76.0f, 768, kColEmeraldGlow, 28, "XcitedStream for PS Vita");
                    font.drawFit(96, cardY + 114.0f, 768, kColText, 17,
                                 "720p60 Hardware-Decoded Xbox Remote Play");
                    font.drawFit(96, cardY + 158.0f, 768, kColTextMuted, 15, authStatus);

                    if (!authBusy) {
                        drawBorderedRect(96, cardY + 196.0f, 280.0f, 48.0f, kColEmerald, kColEmeraldGlow, 2.0f);
                        font.drawInBoxCenter(96, cardY + 196.0f, 280.0f, 48.0f, kColWhite, 18, "[X]  Sign in with Xbox");
                    }
                    font.drawFit(96, cardY + cardH - 36.0f, 768, kColTextMuted, 14,
                                 "Tip: Enable Remote Play in Xbox Settings and connect Vita to your LAN Wi-Fi.");
                }
                drawBottomBar(font, "[X] Sign in with Xbox   |   PS Button: Home / Exit");
            } else if (app.activeTab == UiTab::Consoles) {
                font.drawFit(24, contentTop + 20.0f, 320, kColWhite, 20, "Your Xbox Consoles");
                font.drawRightFit(936, contentTop + 20.0f, 560, kColTextMuted, 14, consolesStatus);

                const float listTop = contentTop + 36.0f;
                if (consolesCopy.empty()) {
                    drawBorderedRect(24, listTop, 912, 130, kColSurface, kColBorder, 1.5f);
                    font.drawInBoxLeft(24, listTop, 130, 28, 856, kColText, 17,
                                       consolesBusy ? "Refreshing consoles from Xbox Live..."
                                                    : "No consoles listed yet. Press [Square] to refresh.");
                } else {
                    const int maxVis = std::min<int>(static_cast<int>(consolesCopy.size()), 4);
                    const float cardH = showUpdBanner ? 74.0f : 78.0f;
                    const float cardGap = 10.0f;
                    for (int i = 0; i < maxVis; ++i) {
                        const auto& c = consolesCopy[i];
                        const bool sel = (app.selectedConsoleIdx == i);
                        const float cy = listTop + i * (cardH + cardGap);
                        drawBorderedRect(24, cy, 912, cardH, sel ? kColSurfaceHi : kColSurface,
                                         sel ? kColEmeraldGlow : kColBorder, sel ? 2.0f : 1.0f);
                        if (sel) {
                            vita2d_draw_rectangle(26, cy + 2, 4, cardH - 4, kColEmeraldGlow);
                        }
                        font.drawFit(44, cy + 31.0f, 680, kColWhite, 20, c.deviceName);
                        const std::string meta = c.consoleType + "   |   Power: " + c.powerState + "   |   ID: " + c.serverId;
                        font.drawFit(44, cy + 56.0f, 680, kColTextMuted, 14, meta);
                        if (sel) {
                            const float btnY = cy + (cardH - 38.0f) * 0.5f;
                            drawBorderedRect(760, btnY, 156, 38, kColEmerald, kColEmeraldGlow, 2.0f);
                            font.drawInBoxCenter(760, btnY, 156, 38, kColWhite, 16, "[X] Stream");
                        }
                    }
                }
                drawBottomBar(font, "[D-Pad] Select   |   [X] Stream   |   [Square] Refresh   |   [L]/[R] Tab");
            } else if (app.activeTab == UiTab::Settings) {
                std::string tuneTxt;
                {
                    std::lock_guard<std::mutex> lock(app.dataMutex);
                    tuneTxt = app.autoTuneSummary;
                }
                font.drawFit(24, contentTop + 18.0f, 520, kColWhite, 19, "Vita Streaming Settings");
                font.drawRightFit(936, contentTop + 18.0f, 360, kColTextMuted, 13, "Auto-saved to ux0:data/XcitedStream/config.json");

                const char* jitterNames[3] = {"1 Frame (Low Latency)", "2 Frames (Balanced)", "3 Frames (Weak Wi-Fi)"};
                const int jIdx = std::clamp(app.config.video.jitterBufferMaxFrames - 1, 0, 2);

                const std::string updVal = upd.updateAvailable
                                               ? (upd.message + "  [X: Install | Sq: Sign Out]")
                                               : (upd.message + "  [X: Check | Sq: Sign Out]");

                const std::string vals[7] = {
                    tuneTxt,
                    std::to_string(app.config.video.maxBitrateKbps / 1000u) + " Mbps (Adaptive REMB + NACK)",
                    jitterNames[jIdx],
                    (app.touchMode == TouchShoulderMode::RearTouch4Zone)
                        ? "Rear Touchpad (Top=LT/RT, Bottom=LS/RS)"
                        : "Front Corners (LT/RT/LS/RS)",
                    std::to_string(static_cast<int>(std::round(app.config.audio.volume * 100.0f))) + "%",
                    app.config.showPerfHud ? "On (FPS, Mbps, Dec, Drop/s)" : "Hidden",
                    updVal,
                };
                const char* labels[7] = {
                    "Auto-Tune (Vita Wi-Fi)",
                    "Target Video Bitrate",
                    "Jitter Buffer Depth",
                    "L2 / R2 / L3 / R3 Mapping",
                    "Audio Volume",
                    "Performance HUD",
                    "Updates & Account",
                };

                const float listTop = contentTop + 30.0f;
                const float availH = contentBottom - listTop;
                const float rowStep = std::floor(availH / 7.0f);
                const float rowH = rowStep - 6.0f;
                for (int i = 0; i < 7; ++i) {
                    const float sy = listTop + i * rowStep;
                    const bool sel = (app.selectedSettingIdx == i);
                    drawBorderedRect(24, sy, 912, rowH, sel ? kColSurfaceHi : kColSurface,
                                     sel ? kColEmeraldGlow : kColBorder, sel ? 2.0f : 1.0f);
                    if (sel) {
                        vita2d_draw_rectangle(26, sy + 2, 4, rowH - 4, kColEmeraldGlow);
                    }
                    font.drawInBoxLeft(24, sy, rowH, 18, 286, kColWhite, 15, labels[i]);
                    font.drawInBoxLeft(330, sy, rowH, 0, 588,
                                       (i == 6 && upd.updateAvailable) ? kColWarn : kColEmeraldGlow,
                                       14, vals[i]);
                }

                drawBottomBar(font, "[Up/Down] Select   |   [Left/Right] Adjust   |   [X] Action   |   [Square] Sign Out");
            } else if (app.activeTab == UiTab::Logs) {
                font.drawFit(24, contentTop + 18.0f, 440, kColWhite, 19, "Diagnostic Logs");
                font.drawRightFit(936, contentTop + 18.0f, 440, kColTextMuted, 13,
                                  "Live HTTP: http://" + (getLocalIpv4().empty() ? "<vita-ip>" : getLocalIpv4()) + ":9876/log");

                const float boxY = contentTop + 30.0f;
                const float boxH = contentBottom - boxY;
                drawBorderedRect(24, boxY, 912, boxH, kColSurface, kColBorder, 1.5f);

                const auto entries = Logger::instance().getRecentEntries(160);
                constexpr float kLineStep = 20.0f;
                const int linesPerPage = std::max(1, static_cast<int>((boxH - 16.0f) / kLineStep));
                const int total = static_cast<int>(entries.size());
                const int maxOffset = std::max(0, total - linesPerPage);
                app.logScrollOffset = std::clamp(app.logScrollOffset, 0, maxOffset);
                const int endIdx = total - app.logScrollOffset;
                const int startIdx = std::max(0, endIdx - linesPerPage);

                float ly = boxY + 22.0f;
                for (int i = startIdx; i < endIdx; ++i) {
                    const auto& e = entries[i];
                    unsigned int col = kColText;
                    if (e.level == LogLevel::Warn) col = kColWarn;
                    else if (e.level == LogLevel::Error) col = kColErr;
                    else if (e.level == LogLevel::Debug) col = kColTextMuted;

                    const std::string line = "[" + e.timestamp + "] [" + e.category + "] " + e.message;
                    font.drawFit(36, ly, 886, col, 13, line);
                    ly += kLineStep;
                }
                drawBottomBar(font, "[Up/Down] Scroll   |   [Square] Clear Logs   |   [L]/[R] Tab");
            }
        }

        vita2d_end_drawing();
        vita2d_swap_buffers();
    }

    stopActiveStream();
    telemetry.stop();
    if (powerCbId >= 0) {
        scePowerUnregisterCallback(powerCbId);
        sceKernelDeleteCallback(powerCbId);
    }
    joinThread(authThread);
    joinThread(consolesThread);
    joinThread(autoTuneThread);

    font.shutdown();
    vita2d_fini();
    shutdownNetwork();
    sceKernelExitProcess(0);
    return 0;
}
