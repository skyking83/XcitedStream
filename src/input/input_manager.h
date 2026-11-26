#pragma once

#include "core/types.h"
#include <windows.h>
#include <array>
#include <vector>
#include <mutex>
#include <functional>
#include <atomic>

namespace xcited {

enum class HotkeyAction {
    None,
    ToggleOverlay,
    TogglePerfHud,
    ToggleFullscreen,
    Screenshot,
    ToggleRecord,
    XboxGuide,
    ToggleMicMute,
    QuickDisconnect,
};

class InputManager {
public:
    using MouseCallback = std::function<void(const MouseInputEvent&)>;
    using KeyboardCallback = std::function<void(const KeyboardInputEvent&)>;
    using HotkeyCallback = std::function<void(HotkeyAction)>;

    InputManager();
    ~InputManager();

    bool init(HWND hwnd);
    void shutdown();

    void updateSettings(const InputSettings& input, const HotkeySettings& hotkeys);
    void setStreamingActive(bool active, bool overlayOpen);

    void setMouseCallback(MouseCallback cb) { onMouse_ = std::move(cb); }
    void setKeyboardCallback(KeyboardCallback cb) { onKeyboard_ = std::move(cb); }
    void setHotkeyCallback(HotkeyCallback cb) { onHotkey_ = std::move(cb); }

    // Called from Win32 WndProc; returns true if message was consumed
    bool handleWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // Polls physical XInput / GameInput controllers + optional KBM virtual gamepad
    std::vector<GamepadState> pollGamepads();

    // Applies 4-motor rumble (left/right + impulse triggers when GameInput is available)
    void applyRumble(const RumbleCommand& cmd);
    void tickRumbleDecay();

    int connectedGamepadCount() const { return connectedCount_.load(); }
    bool hasGameInputImpulseTriggers() const { return hasGameInput_; }

private:
    float applyDeadzone(float v, float dz) const;
    GamepadState buildVirtualKbmGamepad() const;
    HotkeyAction matchHotkey(uint32_t vk) const;

    HWND hwnd_ = nullptr;
    InputSettings inputSettings_;
    HotkeySettings hotkeySettings_;
    std::atomic<bool> streamingActive_{false};
    std::atomic<bool> overlayOpen_{false};
    std::atomic<int> connectedCount_{0};
    bool hasGameInput_ = false;
    HMODULE gameInputDll_ = nullptr;

    MouseCallback onMouse_;
    KeyboardCallback onKeyboard_;
    HotkeyCallback onHotkey_;

    mutable std::mutex kbmMutex_;
    std::array<bool, 256> keyDown_{};
    float kbmMouseDeltaX_ = 0.0f;
    float kbmMouseDeltaY_ = 0.0f;
    uint8_t mouseButtonsMask_ = 0;

    struct ActiveRumble {
        uint64_t endTimeMs = 0;
        bool active = false;
    };
    std::mutex rumbleMutex_;
    std::array<ActiveRumble, 4> activeRumbles_{};
};

} // namespace xcited
