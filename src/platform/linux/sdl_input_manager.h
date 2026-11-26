#pragma once

#include "core/types.h"

#include <SDL2/SDL.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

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
    RequestKeyframe,
};

class SdlInputManager {
public:
    using MouseCallback = std::function<void(const MouseInputEvent&)>;
    using KeyboardCallback = std::function<void(const KeyboardInputEvent&)>;
    using HotkeyCallback = std::function<void(HotkeyAction)>;

    SdlInputManager();
    ~SdlInputManager();

    SdlInputManager(const SdlInputManager&) = delete;
    SdlInputManager& operator=(const SdlInputManager&) = delete;

    bool init();
    void shutdown();

    void updateSettings(const InputSettings& input, const HotkeySettings& hotkeys);
    void setStreamingActive(bool active, bool overlayOpen);

    void setMouseCallback(MouseCallback cb) { onMouse_ = std::move(cb); }
    void setKeyboardCallback(KeyboardCallback cb) { onKeyboard_ = std::move(cb); }
    void setHotkeyCallback(HotkeyCallback cb) { onHotkey_ = std::move(cb); }

    // Called from main SDL event loop; handles hot-plug, keyboard hotkeys, native KBM, and KBM virtual gamepad.
    // Returns true if the event was consumed.
    bool handleSdlEvent(const SDL_Event& ev);

    // Thread-safe: polls up to 4 SDL2 GameControllers (+ optional KBM virtual gamepad) and evaluates Steam Deck chords.
    std::vector<GamepadState> pollGamepads();

    // Applies dual-motor + SDL 2.0.14+ impulse trigger rumble with automatic duration handling.
    void applyRumble(const RumbleCommand& cmd);
    void tickRumbleDecay();

    int connectedGamepadCount() const { return connectedCount_.load(); }
    bool hasTriggerRumble() const { return hasTriggerRumble_.load(); }

private:
    struct ControllerSlot {
        SDL_GameController* controller = nullptr;
        SDL_JoystickID instanceId = -1;
        bool supportsTriggerRumble = false;
    };

    struct ChordTracker {
        HotkeyAction activeChord = HotkeyAction::None;
        uint64_t holdStartMs = 0;
        uint64_t lastFireMs = 0;
        bool firedForCurrentHold = false;
        bool suppressUntilRelease = false;
    };

    void openControllerDevice(int deviceIndex);
    void closeControllerByInstance(SDL_JoystickID instanceId);
    void refreshControllerFlagsLocked();

    float applyDeadzone(float v, float dz) const;
    GamepadState buildVirtualKbmGamepad() const;
    HotkeyAction matchKeyboardHotkey(const SDL_Keysym& keysym) const;
    uint8_t sdlKeyToWinVk(SDL_Keycode sym) const;
    void processSteamDeckChords(uint8_t slotIndex, GamepadState& gp, uint64_t nowMs, std::vector<HotkeyAction>& outFired);

    bool sdlGameControllerOwned_ = false;
    InputSettings inputSettings_;
    HotkeySettings hotkeySettings_;
    std::atomic<bool> streamingActive_{false};
    std::atomic<bool> overlayOpen_{false};
    std::atomic<int> connectedCount_{0};
    std::atomic<bool> hasTriggerRumble_{false};

    MouseCallback onMouse_;
    KeyboardCallback onKeyboard_;
    HotkeyCallback onHotkey_;

    mutable std::mutex controllerMutex_;
    std::array<ControllerSlot, 4> slots_{};
    std::array<ChordTracker, 4> chords_{};

    mutable std::mutex kbmMutex_;
    std::array<bool, SDL_NUM_SCANCODES> scancodeDown_{};
    float kbmMouseDeltaX_ = 0.0f;
    float kbmMouseDeltaY_ = 0.0f;
    uint8_t mouseButtonsMask_ = 0;
};

} // namespace xcited
