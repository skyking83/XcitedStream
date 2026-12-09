#pragma once

#include "core/types.h"
#include "core/auto_tuner.h"
#include "core/auto_updater.h"
#include "auth/xbox_auth.h"
#include "ui/qr_code.h"

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#include <windows.h>
#elif !defined(__ANDROID__)
struct SDL_Window;
union SDL_Event;
#endif

#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <functional>

struct ImFont;

namespace xcited {

struct UiCallbacks {
    std::function<void()> onStartSignIn;
    std::function<void()> onSignOut;
    std::function<void()> onRefreshConsoles;
    std::function<void(const ConsoleInfo&)> onConnectConsole;
    std::function<void()> onDisconnect;
    std::function<void()> onConfigChanged;
    std::function<void()> onTakeScreenshot;
    std::function<void()> onToggleRecording;
    std::function<void()> onSendGuideButton;
    std::function<void()> onRequestKeyframe;
    std::function<void()> onToggleFullscreen;
    std::function<void(bool autoApply)> onRunAutoTune;
    std::function<void()> onApplyAutoTune;
    std::function<void()> onCheckUpdates;
    std::function<void()> onInstallUpdate;
    std::function<void()> onCancelUpdate;
};

struct UiViewState {
    AuthState auth;
    bool deviceCodeActive = false;
    DeviceCodeInfo deviceCode;
    std::string authStatusText;

    SessionState sessionState = SessionState::Disconnected;
    std::string sessionStatusText;
    std::vector<ConsoleInfo> consoles;
    bool loadingConsoles = false;

    StreamStats stats;
    std::string gpuAdapterName;
    int connectedGamepads = 0;
    bool hasImpulseTriggers = false;
    bool isRecording = false;
    double recordingDurationSec = 0.0;
    std::string toastMessage;
    double toastExpireTimeSec = 0.0;

    bool showInStreamDrawer = false;
    bool showLogWindow = false;

    bool autoTuneRunning = false;
    bool showAutoTuneCard = false;
    AutoTuneReport autoTuneReport;

    UpdateStatus updateStatus;

    // Foldable posture & virtual touch gamepad state (used on Android phones & foldables)
    FoldState foldState;
    bool tabletopPreferTouchOverride = false;
    bool tabletopOverrideSet = false;
    bool virtualGamepadActive = false;
    GamepadState virtualGamepadState;
};

class UiManager {
public:
    UiManager();
    ~UiManager();

#ifdef _WIN32
    bool init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context);
    bool handleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
#elif defined(__ANDROID__)
    struct TouchPointer {
        int id = -1;
        float x = 0.0f;
        float y = 0.0f;
    };
    bool initAndroid(uint32_t width, uint32_t height, float density);
    void setAndroidViewport(uint32_t width, uint32_t height, float density);
    void feedAndroidTouch(float x, float y, bool down);
    void setAndroidTouchPointers(const std::vector<TouchPointer>& physicalPointers);
    void feedAndroidGamepadNav(const GamepadState& gp);
    float androidLogicalScale() const { return androidLogicalScale_; }
#else
    bool initLinux(SDL_Window* window, void* glContext);
    bool handleSdlEvent(const SDL_Event* event);
    void setLinuxLogoTexture(uint32_t glTexId, uint32_t w, uint32_t h);
#endif

    void shutdown();

    bool wantsKeyboard() const;
    bool wantsMouse() const;

    // True while UI slide/fade animations are in motion so the main loop renders smoothly
    bool isAnimating() const;

    void render(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks);

private:
    void applyFluentDarkTheme();
    void loadFonts();
#ifdef _WIN32
    void loadEmbeddedLogoTexture(ID3D11Device* device);
#endif
    void samplePerfHistory(const StreamStats& stats);
    void* logoImGuiTextureId() const;

    void renderLauncher(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks);
    void renderHandheldTopBar(UiViewState& viewState, const UiCallbacks& callbacks);
    void renderControllerHintBar(const UiViewState& viewState);
    void handleLauncherGamepadShortcuts(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks);
    void renderSidebar(UiViewState& viewState, const UiCallbacks& callbacks);
    void renderSignInView(UiViewState& viewState, const UiCallbacks& callbacks);
    void renderConsolesView(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks);
    void renderAutoTuneCard(UiViewState& viewState, const UiCallbacks& callbacks);
    void renderSettingsView(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks);
    void renderLogsView(UiViewState& viewState, bool embedded);

    void renderVideoSettingsCards(AppConfig& config, bool compact, bool& changed);
    void renderAudioSettingsCards(AppConfig& config, bool compact, bool& changed);
    void renderInputSettingsCards(AppConfig& config, bool compact, bool& changed);
    void renderCaptureAppSettingsCards(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks, bool compact, bool& changed);
    void renderUpdateBanner(UiViewState& viewState, const UiCallbacks& callbacks);

    void renderPerfHud(const AppConfig& config, const UiViewState& viewState);
    void renderInStreamDrawer(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks);
    void renderToast(UiViewState& viewState);
#ifdef __ANDROID__
    void renderAndroidInStreamOverlays(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks);
    void renderAndroidTouchGamepad(const AppConfig& config,
                                   UiViewState& viewState,
                                   const UiCallbacks& callbacks,
                                   float regionTopY,
                                   float regionBottomY,
                                   bool solidBackdrop);
    void renderFoldableTabletopDeck(AppConfig& config,
                                    UiViewState& viewState,
                                    const UiCallbacks& callbacks,
                                    float deckTopY);
#endif

    bool initialized_ = false;
    bool handheldMode_ = false;
    float uiScale_ = 1.0f;
    bool focusContentNextFrame_ = false;
    bool wasDrawerOpen_ = false;
    bool focusDrawerNextFrame_ = false;

    int activeNav_ = 0;         // 0=Consoles, 1=Settings, 2=Logs
    int activeSettingsTab_ = 0; // 0=Video, 1=Audio, 2=Input, 3=Capture & App
    int activeDrawerTab_ = 0;   // Handheld: 0=Quick, 1=Video, 2=Audio, 3=Input | Desktop: 0=Video, 1=Audio, 2=Input
    int logFilterLevel_ = 0;    // 0=All, 1=Info+, 2=Warn+, 3=Error

    // Smooth slide-over drawer animation state
    float drawerAnim_ = 0.0f;
    double lastRenderTimeSec_ = 0.0;

    // Cached QR matrix for Sign-In verification URI
    std::string cachedQrUrl_;
    QrMatrix cachedQr_;

    // Rolling 60-sample telemetry history for Perf HUD sparkline
    static constexpr size_t kSparklineSamples = 60;
    std::array<float, kSparklineSamples> fpsHistory_{};
    std::array<float, kSparklineSamples> bitrateHistory_{};
    size_t historyHead_ = 0;
    size_t historyCount_ = 0;
    double lastHistorySampleSec_ = 0.0;

    // Multi-weight / multi-size typography hierarchy
    ImFont* fontBody_ = nullptr;
    ImFont* fontSemibold_ = nullptr;
    ImFont* fontHeading_ = nullptr;
    ImFont* fontTitle_ = nullptr;
    ImFont* fontSmall_ = nullptr;
    ImFont* fontMono_ = nullptr;

    // Embedded XcitedStream logo GPU texture
#ifdef _WIN32
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> logoSrv_;
#else
    uint32_t glLogoTex_ = 0;
#endif
    uint32_t logoW_ = 0;
    uint32_t logoH_ = 0;
#ifdef __ANDROID__
    uint32_t androidViewportW_ = 1280;
    uint32_t androidViewportH_ = 720;
    float androidDensity_ = 2.625f;
    float androidLogicalScale_ = 2.40f;
    float androidUserScale_ = 1.0f;
    std::vector<TouchPointer> activeTouchPointers_;
    int leftStickPointerId_ = -1;
    int rightStickPointerId_ = -1;
    float leftStickOriginX_ = 0.0f;
    float leftStickOriginY_ = 0.0f;
    float rightStickOriginX_ = 0.0f;
    float rightStickOriginY_ = 0.0f;
    uint32_t prevVirtualButtonMask_ = 0;
#endif
};

} // namespace xcited
