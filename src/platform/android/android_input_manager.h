#pragma once

#include "core/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace xcited {

// Thread-safe Android gamepad & rumble manager fed by Kotlin KeyEvent/MotionEvent callbacks.
// Supports Xbox Wireless, GameSir/Backbone USB-C, DualSense, and standard Android HID gamepads.
class AndroidInputManager {
public:
    AndroidInputManager();
    ~AndroidInputManager() = default;

    void updateSettings(const InputSettings& inputSettings);
    void setOverlayToggleCallback(std::function<void()> cb) { onToggleOverlay_ = std::move(cb); }

    // Called from Kotlin UI thread on controller KeyEvent / MotionEvent
    void onControllerPresence(bool connected);
    void onKeyEvent(int keyCode, bool down);
    void onMotionAxes(float lx, float ly, float rx, float ry, float lt, float rt, float hatX, float hatY);

    // Called from UI render thread with live multi-touch virtual Xbox gamepad state
    void setVirtualGamepadState(const GamepadState& state, bool active);

    // Called at 125 Hz by StreamSession::inputLoopThread
    std::vector<GamepadState> pollGamepads();
    GamepadState latestGamepadSnapshot() const;
    int connectedGamepadCount() const { return controllerConnected_.load() ? 1 : 0; }

    // Called from StreamSession on Xbox rumble packets
    void applyRumble(const RumbleCommand& cmd);

private:
    static float applyStickDeadzone(float v, float dz);
    static float applyTriggerDeadzone(float v, float dz);

    mutable std::mutex mutex_;
    GamepadState rawState_{};
    GamepadState virtualState_{};
    InputSettings settings_{};
    std::atomic<bool> controllerConnected_{false};
    std::atomic<bool> virtualActive_{false};

    // View + Menu chord detection to toggle in-stream overlay drawer cleanly from any controller
    bool overlayChordActive_ = false;
    double overlayChordStartSec_ = 0.0;
    std::function<void()> onToggleOverlay_;
};

} // namespace xcited
