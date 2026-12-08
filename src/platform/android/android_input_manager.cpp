#include "platform/android/android_input_manager.h"
#include "platform/android/android_bridge.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace xcited {

namespace {

// Standard Android KeyEvent.KEYCODE_* constants
constexpr int kKeycodeDpadUp = 19;
constexpr int kKeycodeDpadDown = 20;
constexpr int kKeycodeDpadLeft = 21;
constexpr int kKeycodeDpadRight = 22;
constexpr int kKeycodeButtonA = 96;
constexpr int kKeycodeButtonB = 97;
constexpr int kKeycodeButtonX = 99;
constexpr int kKeycodeButtonY = 100;
constexpr int kKeycodeButtonL1 = 102;
constexpr int kKeycodeButtonR1 = 103;
constexpr int kKeycodeButtonL2 = 104;
constexpr int kKeycodeButtonR2 = 105;
constexpr int kKeycodeButtonThumbL = 106;
constexpr int kKeycodeButtonThumbR = 107;
constexpr int kKeycodeButtonStart = 108;
constexpr int kKeycodeButtonSelect = 109;
constexpr int kKeycodeButtonMode = 110;

double nowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

AndroidInputManager::AndroidInputManager() {
    rawState_.index = 0;
    rawState_.connected = false;
}

void AndroidInputManager::updateSettings(const InputSettings& inputSettings) {
    std::lock_guard<std::mutex> lock(mutex_);
    settings_ = inputSettings;
}

void AndroidInputManager::onControllerPresence(bool connected) {
    controllerConnected_.store(connected, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mutex_);
    rawState_.connected = connected;
    if (!connected) {
        rawState_ = GamepadState{};
        rawState_.index = 0;
        rawState_.connected = false;
    }
}

void AndroidInputManager::onKeyEvent(int keyCode, bool down) {
    bool triggerOverlay = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rawState_.connected = true;
        controllerConnected_.store(true, std::memory_order_release);

        switch (keyCode) {
            case kKeycodeButtonA:      rawState_.a = down; break;
            case kKeycodeButtonB:      rawState_.b = down; break;
            case kKeycodeButtonX:      rawState_.x = down; break;
            case kKeycodeButtonY:      rawState_.y = down; break;
            case kKeycodeButtonL1:     rawState_.leftShoulder = down; break;
            case kKeycodeButtonR1:     rawState_.rightShoulder = down; break;
            case kKeycodeButtonL2:     rawState_.leftTrigger = down ? 1.0f : 0.0f; break;
            case kKeycodeButtonR2:     rawState_.rightTrigger = down ? 1.0f : 0.0f; break;
            case kKeycodeButtonThumbL: rawState_.leftThumb = down; break;
            case kKeycodeButtonThumbR: rawState_.rightThumb = down; break;
            case kKeycodeButtonStart:  rawState_.menu = down; break;
            case kKeycodeButtonSelect: rawState_.view = down; break;
            case kKeycodeButtonMode:   rawState_.nexus = down; break;
            case kKeycodeDpadUp:       rawState_.dpadUp = down; break;
            case kKeycodeDpadDown:     rawState_.dpadDown = down; break;
            case kKeycodeDpadLeft:     rawState_.dpadLeft = down; break;
            case kKeycodeDpadRight:    rawState_.dpadRight = down; break;
            default: break;
        }

        // View + Menu held together toggles the in-stream quick drawer
        if (rawState_.view && rawState_.menu) {
            const double t = nowSec();
            if (!overlayChordActive_) {
                overlayChordActive_ = true;
                overlayChordStartSec_ = t;
            } else if ((t - overlayChordStartSec_) >= 0.18) {
                triggerOverlay = true;
                overlayChordStartSec_ = t + 10.0; // Debounce until released
            }
        } else {
            overlayChordActive_ = false;
        }
    }

    if (triggerOverlay && onToggleOverlay_) {
        onToggleOverlay_();
    }
}

void AndroidInputManager::onMotionAxes(float lx, float ly, float rx, float ry,
                                       float lt, float rt, float hatX, float hatY) {
    std::lock_guard<std::mutex> lock(mutex_);
    rawState_.connected = true;
    controllerConnected_.store(true, std::memory_order_release);

    // Android Y axes are negative-up; Xbox protocol expects positive-up
    rawState_.leftThumbX = std::clamp(lx, -1.0f, 1.0f);
    rawState_.leftThumbY = std::clamp(-ly, -1.0f, 1.0f);
    rawState_.rightThumbX = std::clamp(rx, -1.0f, 1.0f);
    rawState_.rightThumbY = std::clamp(-ry, -1.0f, 1.0f);
    rawState_.leftTrigger = std::clamp(lt, 0.0f, 1.0f);
    rawState_.rightTrigger = std::clamp(rt, 0.0f, 1.0f);

    rawState_.dpadLeft = (hatX < -0.5f);
    rawState_.dpadRight = (hatX > 0.5f);
    rawState_.dpadUp = (hatY < -0.5f);
    rawState_.dpadDown = (hatY > 0.5f);
}

float AndroidInputManager::applyStickDeadzone(float v, float dz) {
    const float a = std::fabs(v);
    if (a <= dz) return 0.0f;
    const float scaled = (a - dz) / std::max(0.01f, 1.0f - dz);
    return std::copysign(std::clamp(scaled, 0.0f, 1.0f), v);
}

float AndroidInputManager::applyTriggerDeadzone(float v, float dz) {
    if (v <= dz) return 0.0f;
    return std::clamp((v - dz) / std::max(0.01f, 1.0f - dz), 0.0f, 1.0f);
}

GamepadState AndroidInputManager::latestGamepadSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    GamepadState out = rawState_;
    out.leftThumbX = applyStickDeadzone(out.leftThumbX, settings_.leftStickDeadzone);
    out.leftThumbY = applyStickDeadzone(out.leftThumbY, settings_.leftStickDeadzone);
    out.rightThumbX = applyStickDeadzone(out.rightThumbX, settings_.rightStickDeadzone);
    out.rightThumbY = applyStickDeadzone(out.rightThumbY, settings_.rightStickDeadzone);
    out.leftTrigger = applyTriggerDeadzone(out.leftTrigger, settings_.triggerDeadzone);
    out.rightTrigger = applyTriggerDeadzone(out.rightTrigger, settings_.triggerDeadzone);
    return out;
}

std::vector<GamepadState> AndroidInputManager::pollGamepads() {
    std::vector<GamepadState> out;
    if (!controllerConnected_.load(std::memory_order_acquire)) {
        return out;
    }
    out.push_back(latestGamepadSnapshot());
    return out;
}

void AndroidInputManager::applyRumble(const RumbleCommand& cmd) {
    float strength = 1.0f;
    bool enabled = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled = settings_.enableRumble;
        strength = std::clamp(settings_.rumbleStrength, 0.0f, 1.0f);
    }
    if (!enabled || strength <= 0.01f) {
        androidTriggerRumble(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }
    androidTriggerRumble(
        std::clamp(cmd.leftMotor * strength, 0.0f, 1.0f),
        std::clamp(cmd.rightMotor * strength, 0.0f, 1.0f),
        std::clamp(cmd.leftTrigger * strength, 0.0f, 1.0f),
        std::clamp(cmd.rightTrigger * strength, 0.0f, 1.0f));
}

} // namespace xcited
