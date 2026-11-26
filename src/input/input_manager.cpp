#include "input/input_manager.h"
#include "core/logger.h"

#include <xinput.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace xcited {

namespace {

uint64_t steadyNowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void applyRadialDeadzone(float rawX, float rawY, float dz, float& outX, float& outY) {
    dz = std::clamp(dz, 0.0f, 0.95f);
    const float mag = std::hypot(rawX, rawY);
    if (mag <= dz || mag <= 1e-6f) {
        outX = 0.0f;
        outY = 0.0f;
        return;
    }
    const float scaled = std::clamp((mag - dz) / (1.0f - dz), 0.0f, 1.0f);
    const float factor = scaled / mag;
    outX = std::clamp(rawX * factor, -1.0f, 1.0f);
    outY = std::clamp(rawY * factor, -1.0f, 1.0f);
}

} // namespace

InputManager::InputManager() = default;

InputManager::~InputManager() {
    shutdown();
}

bool InputManager::init(HWND hwnd) {
    hwnd_ = hwnd;

    gameInputDll_ = LoadLibraryW(L"GameInput.dll");
    hasGameInput_ = (gameInputDll_ != nullptr);
    if (hasGameInput_) {
        LOG_INFO("Input", "GameInput.dll detected (impulse trigger runtime available).");
    } else {
        LOG_INFO("Input", "GameInput.dll not installed; using XInput with blended trigger rumble fallback.");
    }

    if (hwnd_) {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
        rid.usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
        rid.dwFlags = 0;
        rid.hwndTarget = hwnd_;
        if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
            LOG_WARN("Input", "Failed to register Raw Input mouse device.");
        }
    }

    return true;
}

void InputManager::shutdown() {
    XINPUT_VIBRATION zero{};
    for (DWORD i = 0; i < 4; ++i) {
        XInputSetState(i, &zero);
    }
    {
        std::lock_guard<std::mutex> lock(rumbleMutex_);
        for (auto& r : activeRumbles_) {
            r.active = false;
            r.endTimeMs = 0;
        }
    }
    if (gameInputDll_) {
        FreeLibrary(gameInputDll_);
        gameInputDll_ = nullptr;
    }
    hasGameInput_ = false;
    hwnd_ = nullptr;
}

void InputManager::updateSettings(const InputSettings& input, const HotkeySettings& hotkeys) {
    std::lock_guard<std::mutex> lock(kbmMutex_);
    inputSettings_ = input;
    hotkeySettings_ = hotkeys;
}

void InputManager::setStreamingActive(bool active, bool overlayOpen) {
    streamingActive_.store(active);
    overlayOpen_.store(overlayOpen);
    if (!active || overlayOpen) {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        kbmMouseDeltaX_ = 0.0f;
        kbmMouseDeltaY_ = 0.0f;
        if (!active) {
            keyDown_.fill(false);
            mouseButtonsMask_ = 0;
        }
    }
}

float InputManager::applyDeadzone(float v, float dz) const {
    dz = std::clamp(dz, 0.0f, 0.95f);
    const float absV = std::fabs(v);
    if (absV <= dz) {
        return 0.0f;
    }
    const float scaled = std::clamp((absV - dz) / (1.0f - dz), 0.0f, 1.0f);
    return (v < 0.0f) ? -scaled : scaled;
}

HotkeyAction InputManager::matchHotkey(uint32_t vk) const {
    // Support Ctrl+Shift+O as an alternate overlay toggle hotkey
    if (vk == 'O' && (GetKeyState(VK_CONTROL) & 0x8000) != 0 && (GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        return HotkeyAction::ToggleOverlay;
    }

    HotkeySettings hk;
    {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        hk = hotkeySettings_;
    }

    if (vk != 0 && vk == hk.toggleOverlayVk) return HotkeyAction::ToggleOverlay;
    if (vk != 0 && vk == hk.togglePerfHudVk) return HotkeyAction::TogglePerfHud;
    if (vk != 0 && vk == hk.toggleFullscreenVk) return HotkeyAction::ToggleFullscreen;
    if (vk != 0 && vk == hk.screenshotVk) return HotkeyAction::Screenshot;
    if (vk != 0 && vk == hk.toggleRecordVk) return HotkeyAction::ToggleRecord;
    if (vk != 0 && vk == hk.xboxGuideVk) return HotkeyAction::XboxGuide;
    if (vk != 0 && vk == hk.toggleMicMuteVk) return HotkeyAction::ToggleMicMute;
    if (vk != 0 && vk == hk.quickDisconnectVk) return HotkeyAction::QuickDisconnect;
    return HotkeyAction::None;
}

bool InputManager::handleWindowMessage(HWND /*hwnd*/, UINT msg, WPARAM wParam, LPARAM lParam) {
    const bool streamingNoOverlay = streamingActive_.load() && !overlayOpen_.load();

    switch (msg) {
        case WM_KILLFOCUS: {
            std::lock_guard<std::mutex> lock(kbmMutex_);
            keyDown_.fill(false);
            mouseButtonsMask_ = 0;
            kbmMouseDeltaX_ = 0.0f;
            kbmMouseDeltaY_ = 0.0f;
            return false;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            const uint32_t vk = static_cast<uint32_t>(wParam) & 0xFFu;
            const bool isRepeat = (lParam & (1LL << 30)) != 0;

            bool enableVirtual = false;
            bool enableNative = false;
            {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                keyDown_[vk] = true;
                enableVirtual = inputSettings_.enableKbmVirtualGamepad;
                enableNative = inputSettings_.enableNativeKbm;
            }

            if (!isRepeat) {
                const HotkeyAction action = matchHotkey(vk);
                if (action != HotkeyAction::None) {
                    if (onHotkey_) {
                        onHotkey_(action);
                    }
                    return true;
                }
            }

            if (streamingNoOverlay) {
                if (enableVirtual) {
                    return true;
                }
                if (enableNative && onKeyboard_) {
                    KeyboardInputEvent ev{};
                    ev.pressed = true;
                    ev.vkey = static_cast<uint8_t>(vk);
                    onKeyboard_(ev);
                    return true;
                }
            }
            return false;
        }

        case WM_KEYUP:
        case WM_SYSKEYUP: {
            const uint32_t vk = static_cast<uint32_t>(wParam) & 0xFFu;
            bool enableVirtual = false;
            bool enableNative = false;
            {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                keyDown_[vk] = false;
                enableVirtual = inputSettings_.enableKbmVirtualGamepad;
                enableNative = inputSettings_.enableNativeKbm;
            }

            if (streamingNoOverlay) {
                if (enableVirtual) {
                    return true;
                }
                if (enableNative && onKeyboard_) {
                    KeyboardInputEvent ev{};
                    ev.pressed = false;
                    ev.vkey = static_cast<uint8_t>(vk);
                    onKeyboard_(ev);
                    return true;
                }
            }
            return false;
        }

        case WM_INPUT: {
            if (!streamingNoOverlay) {
                return false;
            }

            UINT dwSize = 0;
            GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &dwSize, sizeof(RAWINPUTHEADER));
            if (dwSize == 0 || dwSize > 1024) {
                return false;
            }

            std::vector<uint8_t> rawBuf(dwSize);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                                rawBuf.data(), &dwSize, sizeof(RAWINPUTHEADER)) != dwSize) {
                return false;
            }

            const auto* raw = reinterpret_cast<const RAWINPUT*>(rawBuf.data());
            if (raw->header.dwType != RIM_TYPEMOUSE) {
                return false;
            }
            if ((raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) {
                return false;
            }

            const LONG dx = raw->data.mouse.lLastX;
            const LONG dy = raw->data.mouse.lLastY;
            if (dx == 0 && dy == 0) {
                return false;
            }

            bool enableVirtual = false;
            bool enableNative = false;
            float sensitivity = 1.0f;
            uint8_t buttons = 0;
            {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                enableVirtual = inputSettings_.enableKbmVirtualGamepad;
                enableNative = inputSettings_.enableNativeKbm;
                sensitivity = std::clamp(inputSettings_.mouseSensitivity, 0.1f, 5.0f);
                buttons = mouseButtonsMask_;
                if (enableVirtual) {
                    kbmMouseDeltaX_ += static_cast<float>(dx);
                    kbmMouseDeltaY_ += static_cast<float>(dy);
                }
            }

            if (!enableVirtual && enableNative && onMouse_) {
                MouseInputEvent ev{};
                ev.x = static_cast<int32_t>(std::lrintf(static_cast<float>(dx) * sensitivity));
                ev.y = static_cast<int32_t>(std::lrintf(static_cast<float>(dy) * sensitivity));
                ev.buttons = buttons;
                ev.relative = 1;
                onMouse_(ev);
                return true;
            }
            return enableVirtual;
        }

        case WM_MOUSEMOVE: {
            // Relative motion is handled at lowest latency via WM_INPUT
            return false;
        }

        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP: {
            const bool down = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN);
            uint8_t bit = 0;
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) bit = 0x01;
            else if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) bit = 0x02;
            else if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) bit = 0x04;

            bool enableVirtual = false;
            bool enableNative = false;
            uint8_t mask = 0;
            {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                if (down) mouseButtonsMask_ |= bit;
                else mouseButtonsMask_ &= static_cast<uint8_t>(~bit);
                mask = mouseButtonsMask_;
                enableVirtual = inputSettings_.enableKbmVirtualGamepad;
                enableNative = inputSettings_.enableNativeKbm;
            }

            if (streamingNoOverlay) {
                if (enableVirtual) {
                    return true;
                }
                if (enableNative && onMouse_) {
                    MouseInputEvent ev{};
                    ev.buttons = mask;
                    ev.relative = 1;
                    onMouse_(ev);
                    return true;
                }
            }
            return false;
        }

        case WM_MOUSEWHEEL: {
            if (!streamingNoOverlay) {
                return false;
            }
            const int wheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
            bool enableVirtual = false;
            bool enableNative = false;
            uint8_t mask = 0;
            {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                enableVirtual = inputSettings_.enableKbmVirtualGamepad;
                enableNative = inputSettings_.enableNativeKbm;
                mask = mouseButtonsMask_;
            }
            if (!enableVirtual && enableNative && onMouse_) {
                MouseInputEvent ev{};
                ev.wheelY = wheelDelta;
                ev.buttons = mask;
                ev.relative = 1;
                onMouse_(ev);
                return true;
            }
            return false;
        }

        default:
            return false;
    }
}

GamepadState InputManager::buildVirtualKbmGamepad() const {
    std::lock_guard<std::mutex> lock(kbmMutex_);

    GamepadState gp{};
    gp.index = 0;
    gp.connected = true;

    const auto pressed = [&](int vk) -> bool {
        return vk >= 0 && vk < 256 && keyDown_[static_cast<size_t>(vk)];
    };

    // WASD -> Left Stick
    float lx = 0.0f;
    float ly = 0.0f;
    if (pressed('W')) ly += 1.0f;
    if (pressed('S')) ly -= 1.0f;
    if (pressed('D')) lx += 1.0f;
    if (pressed('A')) lx -= 1.0f;
    const float lLen = std::hypot(lx, ly);
    if (lLen > 1.0f) {
        lx /= lLen;
        ly /= lLen;
    }
    gp.leftThumbX = lx;
    gp.leftThumbY = ly;

    // Mouse delta -> Right Stick
    const float sens = std::clamp(inputSettings_.mouseSensitivity, 0.1f, 5.0f) * 0.045f;
    gp.rightThumbX = std::clamp(kbmMouseDeltaX_ * sens, -1.0f, 1.0f);
    gp.rightThumbY = std::clamp(-kbmMouseDeltaY_ * sens, -1.0f, 1.0f);

    // Face & Shoulder buttons
    gp.a = pressed(VK_SPACE);
    gp.b = pressed(VK_CONTROL) || pressed(VK_LCONTROL) || pressed(VK_RCONTROL) || pressed('C');
    gp.x = pressed('R');
    gp.y = pressed('E') || pressed('F');
    gp.leftShoulder = pressed('Q');
    gp.rightShoulder = pressed(VK_TAB);
    gp.menu = pressed(VK_ESCAPE);
    gp.view = pressed('M');
    gp.leftThumb = pressed(VK_SHIFT) || pressed(VK_LSHIFT) || pressed(VK_RSHIFT);
    gp.rightThumb = ((mouseButtonsMask_ & 0x04) != 0) || pressed('V');

    // D-Pad -> Arrow keys
    gp.dpadUp = pressed(VK_UP);
    gp.dpadDown = pressed(VK_DOWN);
    gp.dpadLeft = pressed(VK_LEFT);
    gp.dpadRight = pressed(VK_RIGHT);

    // Triggers -> LMB (RT), RMB (LT)
    gp.rightTrigger = ((mouseButtonsMask_ & 0x01) != 0) ? 1.0f : 0.0f;
    gp.leftTrigger = ((mouseButtonsMask_ & 0x02) != 0) ? 1.0f : 0.0f;

    return gp;
}

std::vector<GamepadState> InputManager::pollGamepads() {
    tickRumbleDecay();

    InputSettings settings;
    {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        settings = inputSettings_;
    }

    std::vector<GamepadState> gamepads;
    gamepads.reserve(4);
    int physicalConnected = 0;

    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_STATE xs{};
        if (XInputGetState(i, &xs) != ERROR_SUCCESS) {
            continue;
        }
        ++physicalConnected;

        const XINPUT_GAMEPAD& pad = xs.Gamepad;
        GamepadState gp{};
        gp.index = static_cast<uint8_t>(i);
        gp.connected = true;

        gp.menu = (pad.wButtons & XINPUT_GAMEPAD_START) != 0;
        gp.view = (pad.wButtons & XINPUT_GAMEPAD_BACK) != 0;
        gp.a = (pad.wButtons & XINPUT_GAMEPAD_A) != 0;
        gp.b = (pad.wButtons & XINPUT_GAMEPAD_B) != 0;
        gp.x = (pad.wButtons & XINPUT_GAMEPAD_X) != 0;
        gp.y = (pad.wButtons & XINPUT_GAMEPAD_Y) != 0;
        gp.dpadUp = (pad.wButtons & XINPUT_GAMEPAD_DPAD_UP) != 0;
        gp.dpadDown = (pad.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) != 0;
        gp.dpadLeft = (pad.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) != 0;
        gp.dpadRight = (pad.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) != 0;
        gp.leftShoulder = (pad.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0;
        gp.rightShoulder = (pad.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) != 0;
        gp.leftThumb = (pad.wButtons & XINPUT_GAMEPAD_LEFT_THUMB) != 0;
        gp.rightThumb = (pad.wButtons & XINPUT_GAMEPAD_RIGHT_THUMB) != 0;

        const float rawLX = std::clamp(static_cast<float>(pad.sThumbLX) / 32767.0f, -1.0f, 1.0f);
        const float rawLY = std::clamp(static_cast<float>(pad.sThumbLY) / 32767.0f, -1.0f, 1.0f);
        const float rawRX = std::clamp(static_cast<float>(pad.sThumbRX) / 32767.0f, -1.0f, 1.0f);
        const float rawRY = std::clamp(static_cast<float>(pad.sThumbRY) / 32767.0f, -1.0f, 1.0f);

        applyRadialDeadzone(rawLX, rawLY, settings.leftStickDeadzone, gp.leftThumbX, gp.leftThumbY);
        applyRadialDeadzone(rawRX, rawRY, settings.rightStickDeadzone, gp.rightThumbX, gp.rightThumbY);

        gp.leftTrigger = applyDeadzone(static_cast<float>(pad.bLeftTrigger) / 255.0f, settings.triggerDeadzone);
        gp.rightTrigger = applyDeadzone(static_cast<float>(pad.bRightTrigger) / 255.0f, settings.triggerDeadzone);

        gamepads.push_back(gp);
    }

    connectedCount_.store(physicalConnected);

    if (streamingActive_.load() && !overlayOpen_.load() && settings.enableKbmVirtualGamepad) {
        GamepadState vpad = buildVirtualKbmGamepad();
        {
            std::lock_guard<std::mutex> lock(kbmMutex_);
            // Smoothly decay residual mouse delta so camera motion feels responsive without sticking
            kbmMouseDeltaX_ *= 0.25f;
            kbmMouseDeltaY_ *= 0.25f;
            if (std::fabs(kbmMouseDeltaX_) < 0.05f) kbmMouseDeltaX_ = 0.0f;
            if (std::fabs(kbmMouseDeltaY_) < 0.05f) kbmMouseDeltaY_ = 0.0f;
        }

        auto it = std::find_if(gamepads.begin(), gamepads.end(),
                               [](const GamepadState& g) { return g.index == 0; });
        if (it == gamepads.end()) {
            gamepads.insert(gamepads.begin(), vpad);
        } else {
            // Merge virtual KBM gamepad onto index 0 alongside any connected pad
            it->a = it->a || vpad.a;
            it->b = it->b || vpad.b;
            it->x = it->x || vpad.x;
            it->y = it->y || vpad.y;
            it->menu = it->menu || vpad.menu;
            it->view = it->view || vpad.view;
            it->leftShoulder = it->leftShoulder || vpad.leftShoulder;
            it->rightShoulder = it->rightShoulder || vpad.rightShoulder;
            it->leftThumb = it->leftThumb || vpad.leftThumb;
            it->rightThumb = it->rightThumb || vpad.rightThumb;
            it->dpadUp = it->dpadUp || vpad.dpadUp;
            it->dpadDown = it->dpadDown || vpad.dpadDown;
            it->dpadLeft = it->dpadLeft || vpad.dpadLeft;
            it->dpadRight = it->dpadRight || vpad.dpadRight;
            if (std::fabs(vpad.leftThumbX) > std::fabs(it->leftThumbX)) it->leftThumbX = vpad.leftThumbX;
            if (std::fabs(vpad.leftThumbY) > std::fabs(it->leftThumbY)) it->leftThumbY = vpad.leftThumbY;
            if (std::fabs(vpad.rightThumbX) > std::fabs(it->rightThumbX)) it->rightThumbX = vpad.rightThumbX;
            if (std::fabs(vpad.rightThumbY) > std::fabs(it->rightThumbY)) it->rightThumbY = vpad.rightThumbY;
            it->leftTrigger = std::max(it->leftTrigger, vpad.leftTrigger);
            it->rightTrigger = std::max(it->rightTrigger, vpad.rightTrigger);
        }
    }

    return gamepads;
}

void InputManager::applyRumble(const RumbleCommand& cmd) {
    if (cmd.gamepadIndex >= 4) {
        return;
    }

    InputSettings settings;
    {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        settings = inputSettings_;
    }

    if (!settings.enableRumble) {
        XINPUT_VIBRATION zero{};
        XInputSetState(cmd.gamepadIndex, &zero);
        std::lock_guard<std::mutex> lock(rumbleMutex_);
        activeRumbles_[cmd.gamepadIndex].active = false;
        return;
    }

    const float strength = std::clamp(settings.rumbleStrength, 0.0f, 2.0f);
    float left = std::clamp(cmd.leftMotor, 0.0f, 1.0f);
    float right = std::clamp(cmd.rightMotor, 0.0f, 1.0f);

    if (settings.enableImpulseTriggers) {
        // Gently blend impulse trigger motors into the high-frequency motor for XInput controllers
        const float triggerPeak = std::max(std::clamp(cmd.leftTrigger, 0.0f, 1.0f),
                                           std::clamp(cmd.rightTrigger, 0.0f, 1.0f));
        right = std::clamp(right + triggerPeak * 0.35f, 0.0f, 1.0f);
    }

    left = std::clamp(left * strength, 0.0f, 1.0f);
    right = std::clamp(right * strength, 0.0f, 1.0f);

    XINPUT_VIBRATION vib{};
    vib.wLeftMotorSpeed = static_cast<WORD>(std::lrintf(left * 65535.0f));
    vib.wRightMotorSpeed = static_cast<WORD>(std::lrintf(right * 65535.0f));
    XInputSetState(cmd.gamepadIndex, &vib);

    std::lock_guard<std::mutex> lock(rumbleMutex_);
    if (vib.wLeftMotorSpeed == 0 && vib.wRightMotorSpeed == 0) {
        activeRumbles_[cmd.gamepadIndex].active = false;
        activeRumbles_[cmd.gamepadIndex].endTimeMs = 0;
    } else {
        const uint64_t duration = (cmd.durationMs > 0) ? cmd.durationMs : 250;
        activeRumbles_[cmd.gamepadIndex].active = true;
        activeRumbles_[cmd.gamepadIndex].endTimeMs = steadyNowMs() + duration;
    }
}

void InputManager::tickRumbleDecay() {
    const uint64_t now = steadyNowMs();
    std::lock_guard<std::mutex> lock(rumbleMutex_);
    for (DWORD i = 0; i < 4; ++i) {
        if (activeRumbles_[i].active && now >= activeRumbles_[i].endTimeMs) {
            XINPUT_VIBRATION zero{};
            XInputSetState(i, &zero);
            activeRumbles_[i].active = false;
            activeRumbles_[i].endTimeMs = 0;
        }
    }
}

} // namespace xcited
