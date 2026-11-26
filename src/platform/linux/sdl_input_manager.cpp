#include "platform/linux/sdl_input_manager.h"
#include "core/logger.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

namespace xcited {

namespace {

constexpr uint64_t kChordHoldMs = 80;       // Short hold debounce so normal gameplay never misfires
constexpr uint64_t kChordCooldownMs = 350;  // Minimum interval between consecutive chord fires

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

SdlInputManager::SdlInputManager() = default;

SdlInputManager::~SdlInputManager() {
    shutdown();
}

bool SdlInputManager::init() {
    if ((SDL_WasInit(SDL_INIT_GAMECONTROLLER) & SDL_INIT_GAMECONTROLLER) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
            LOG_ERROR("SdlInput", std::string("SDL_InitSubSystem(GAMECONTROLLER) failed: ") + SDL_GetError());
            return false;
        }
        sdlGameControllerOwned_ = true;
    }

    // Keep controller input active even if Gamescope or Wayland compositor briefly shifts focus
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    const int numJoysticks = SDL_NumJoysticks();
    for (int i = 0; i < numJoysticks; ++i) {
        if (SDL_IsGameController(i)) {
            openControllerDevice(i);
        }
    }

    LOG_INFO("SdlInput",
             "SDL2 GameController input initialized (" + std::to_string(connectedCount_.load()) +
             " controller(s), triggerRumble=" + (hasTriggerRumble_.load() ? "true" : "false") + ")");
    return true;
}

void SdlInputManager::shutdown() {
    {
        std::lock_guard<std::mutex> lock(controllerMutex_);
        for (auto& slot : slots_) {
            if (slot.controller) {
                SDL_GameControllerRumble(slot.controller, 0, 0, 0);
#if SDL_VERSION_ATLEAST(2, 0, 14)
                SDL_GameControllerRumbleTriggers(slot.controller, 0, 0, 0);
#endif
                SDL_GameControllerClose(slot.controller);
                slot.controller = nullptr;
                slot.instanceId = -1;
                slot.supportsTriggerRumble = false;
            }
        }
        for (auto& chord : chords_) {
            chord = ChordTracker{};
        }
        connectedCount_.store(0);
        hasTriggerRumble_.store(false);
    }

    if (sdlGameControllerOwned_) {
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        sdlGameControllerOwned_ = false;
    }
}

void SdlInputManager::openControllerDevice(int deviceIndex) {
    if (!SDL_IsGameController(deviceIndex)) {
        return;
    }

    std::lock_guard<std::mutex> lock(controllerMutex_);

    const SDL_JoystickID targetInstance = SDL_JoystickGetDeviceInstanceID(deviceIndex);
    if (targetInstance >= 0) {
        for (const auto& slot : slots_) {
            if (slot.controller && slot.instanceId == targetInstance) {
                return; // Already opened
            }
        }
    }

    int freeSlot = -1;
    for (int i = 0; i < 4; ++i) {
        if (!slots_[static_cast<size_t>(i)].controller) {
            freeSlot = i;
            break;
        }
    }
    if (freeSlot < 0) {
        LOG_WARN("SdlInput", "Maximum of 4 game controllers reached; ignoring additional controller.");
        return;
    }

    SDL_GameController* ctrl = SDL_GameControllerOpen(deviceIndex);
    if (!ctrl) {
        LOG_WARN("SdlInput", std::string("SDL_GameControllerOpen failed: ") + SDL_GetError());
        return;
    }

    SDL_Joystick* joy = SDL_GameControllerGetJoystick(ctrl);
    const SDL_JoystickID instId = joy ? SDL_JoystickInstanceID(joy) : -1;

    bool trigRumble = false;
#if SDL_VERSION_ATLEAST(2, 0, 18)
    trigRumble = (SDL_GameControllerHasRumbleTriggers(ctrl) == SDL_TRUE);
#elif SDL_VERSION_ATLEAST(2, 0, 14)
    trigRumble = (SDL_GameControllerRumbleTriggers(ctrl, 0, 0, 0) == 0);
#endif

    auto& slot = slots_[static_cast<size_t>(freeSlot)];
    slot.controller = ctrl;
    slot.instanceId = instId;
    slot.supportsTriggerRumble = trigRumble;
    chords_[static_cast<size_t>(freeSlot)] = ChordTracker{};

    refreshControllerFlagsLocked();

    const char* name = SDL_GameControllerName(ctrl);
    LOG_INFO("SdlInput",
             "Controller connected [slot " + std::to_string(freeSlot) + "]: " +
             std::string(name ? name : "Unknown Controller") +
             " (triggerRumble=" + (trigRumble ? "yes" : "no") + ")");
}

void SdlInputManager::closeControllerByInstance(SDL_JoystickID instanceId) {
    std::lock_guard<std::mutex> lock(controllerMutex_);
    for (size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].controller && slots_[i].instanceId == instanceId) {
            const char* name = SDL_GameControllerName(slots_[i].controller);
            LOG_INFO("SdlInput",
                     "Controller disconnected [slot " + std::to_string(i) + "]: " +
                     std::string(name ? name : "Unknown Controller"));
            SDL_GameControllerClose(slots_[i].controller);
            slots_[i].controller = nullptr;
            slots_[i].instanceId = -1;
            slots_[i].supportsTriggerRumble = false;
            chords_[i] = ChordTracker{};
            break;
        }
    }
    refreshControllerFlagsLocked();
}

void SdlInputManager::refreshControllerFlagsLocked() {
    int count = 0;
    bool anyTriggerRumble = false;
    for (const auto& slot : slots_) {
        if (slot.controller) {
            ++count;
            if (slot.supportsTriggerRumble) {
                anyTriggerRumble = true;
            }
        }
    }
    connectedCount_.store(count);
    hasTriggerRumble_.store(anyTriggerRumble);
}

void SdlInputManager::updateSettings(const InputSettings& input, const HotkeySettings& hotkeys) {
    std::lock_guard<std::mutex> lock(kbmMutex_);
    inputSettings_ = input;
    hotkeySettings_ = hotkeys;
}

void SdlInputManager::setStreamingActive(bool active, bool overlayOpen) {
    streamingActive_.store(active);
    overlayOpen_.store(overlayOpen);
    if (!active || overlayOpen) {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        kbmMouseDeltaX_ = 0.0f;
        kbmMouseDeltaY_ = 0.0f;
        if (!active) {
            scancodeDown_.fill(false);
            mouseButtonsMask_ = 0;
        }
    }
}

float SdlInputManager::applyDeadzone(float v, float dz) const {
    dz = std::clamp(dz, 0.0f, 0.95f);
    const float absV = std::fabs(v);
    if (absV <= dz) {
        return 0.0f;
    }
    const float scaled = std::clamp((absV - dz) / (1.0f - dz), 0.0f, 1.0f);
    return (v < 0.0f) ? -scaled : scaled;
}

uint8_t SdlInputManager::sdlKeyToWinVk(SDL_Keycode sym) const {
    if (sym >= SDLK_a && sym <= SDLK_z) {
        return static_cast<uint8_t>('A' + (sym - SDLK_a));
    }
    if (sym >= SDLK_0 && sym <= SDLK_9) {
        return static_cast<uint8_t>('0' + (sym - SDLK_0));
    }
    if (sym >= SDLK_F1 && sym <= SDLK_F12) {
        return static_cast<uint8_t>(0x70 + (sym - SDLK_F1)); // VK_F1..VK_F12
    }
    switch (sym) {
        case SDLK_BACKSPACE: return 0x08;
        case SDLK_TAB:       return 0x09;
        case SDLK_RETURN:    return 0x0D;
        case SDLK_ESCAPE:    return 0x1B;
        case SDLK_SPACE:     return 0x20;
        case SDLK_PAGEUP:    return 0x21;
        case SDLK_PAGEDOWN:  return 0x22;
        case SDLK_END:       return 0x23;
        case SDLK_HOME:      return 0x24;
        case SDLK_LEFT:      return 0x25;
        case SDLK_UP:        return 0x26;
        case SDLK_RIGHT:     return 0x27;
        case SDLK_DOWN:      return 0x28;
        case SDLK_INSERT:    return 0x2D;
        case SDLK_DELETE:    return 0x2E;
        case SDLK_LSHIFT:    return 0xA0;
        case SDLK_RSHIFT:    return 0xA1;
        case SDLK_LCTRL:     return 0xA2;
        case SDLK_RCTRL:     return 0xA3;
        case SDLK_LALT:      return 0xA4;
        case SDLK_RALT:      return 0xA5;
        default:             return 0;
    }
}

HotkeyAction SdlInputManager::matchKeyboardHotkey(const SDL_Keysym& keysym) const {
    // Support Ctrl+Shift+O as alternate overlay toggle hotkey
    const bool ctrl = (keysym.mod & KMOD_CTRL) != 0;
    const bool shift = (keysym.mod & KMOD_SHIFT) != 0;
    if (keysym.sym == SDLK_o && ctrl && shift) {
        return HotkeyAction::ToggleOverlay;
    }

    const uint32_t vk = sdlKeyToWinVk(keysym.sym);
    if (vk == 0) {
        return HotkeyAction::None;
    }

    HotkeySettings hk;
    {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        hk = hotkeySettings_;
    }

    if (vk == hk.toggleOverlayVk) return HotkeyAction::ToggleOverlay;
    if (vk == hk.togglePerfHudVk) return HotkeyAction::TogglePerfHud;
    if (vk == hk.toggleFullscreenVk) return HotkeyAction::ToggleFullscreen;
    if (vk == hk.screenshotVk) return HotkeyAction::Screenshot;
    if (vk == hk.toggleRecordVk) return HotkeyAction::ToggleRecord;
    if (vk == hk.xboxGuideVk) return HotkeyAction::XboxGuide;
    if (vk == hk.toggleMicMuteVk) return HotkeyAction::ToggleMicMute;
    if (vk == hk.quickDisconnectVk) return HotkeyAction::QuickDisconnect;
    return HotkeyAction::None;
}

bool SdlInputManager::handleSdlEvent(const SDL_Event& ev) {
    const bool streamingNoOverlay = streamingActive_.load() && !overlayOpen_.load();

    switch (ev.type) {
        case SDL_CONTROLLERDEVICEADDED:
            openControllerDevice(ev.cdevice.which);
            return false;

        case SDL_CONTROLLERDEVICEREMOVED:
            closeControllerByInstance(ev.cdevice.which);
            return false;

        case SDL_WINDOWEVENT:
            if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                scancodeDown_.fill(false);
                mouseButtonsMask_ = 0;
                kbmMouseDeltaX_ = 0.0f;
                kbmMouseDeltaY_ = 0.0f;
            }
            return false;

        case SDL_KEYDOWN: {
            const SDL_Scancode sc = ev.key.keysym.scancode;
            bool enableVirtual = false;
            bool enableNative = false;
            {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                if (sc >= 0 && sc < SDL_NUM_SCANCODES) {
                    scancodeDown_[static_cast<size_t>(sc)] = true;
                }
                enableVirtual = inputSettings_.enableKbmVirtualGamepad;
                enableNative = inputSettings_.enableNativeKbm;
            }

            if (ev.key.repeat == 0) {
                const HotkeyAction action = matchKeyboardHotkey(ev.key.keysym);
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
                const uint8_t vk = sdlKeyToWinVk(ev.key.keysym.sym);
                if (enableNative && vk != 0 && onKeyboard_) {
                    KeyboardInputEvent kev{};
                    kev.pressed = true;
                    kev.vkey = vk;
                    onKeyboard_(kev);
                    return true;
                }
            }
            return false;
        }

        case SDL_KEYUP: {
            const SDL_Scancode sc = ev.key.keysym.scancode;
            bool enableVirtual = false;
            bool enableNative = false;
            {
                std::lock_guard<std::mutex> lock(kbmMutex_);
                if (sc >= 0 && sc < SDL_NUM_SCANCODES) {
                    scancodeDown_[static_cast<size_t>(sc)] = false;
                }
                enableVirtual = inputSettings_.enableKbmVirtualGamepad;
                enableNative = inputSettings_.enableNativeKbm;
            }

            if (streamingNoOverlay) {
                if (enableVirtual) {
                    return true;
                }
                const uint8_t vk = sdlKeyToWinVk(ev.key.keysym.sym);
                if (enableNative && vk != 0 && onKeyboard_) {
                    KeyboardInputEvent kev{};
                    kev.pressed = false;
                    kev.vkey = vk;
                    onKeyboard_(kev);
                    return true;
                }
            }
            return false;
        }

        case SDL_MOUSEMOTION: {
            if (!streamingNoOverlay) {
                return false;
            }
            const int dx = ev.motion.xrel;
            const int dy = ev.motion.yrel;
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
                MouseInputEvent mev{};
                mev.x = static_cast<int32_t>(std::lrintf(static_cast<float>(dx) * sensitivity));
                mev.y = static_cast<int32_t>(std::lrintf(static_cast<float>(dy) * sensitivity));
                mev.buttons = buttons;
                mev.relative = 1;
                onMouse_(mev);
                return true;
            }
            return enableVirtual;
        }

        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP: {
            const bool down = (ev.type == SDL_MOUSEBUTTONDOWN);
            uint8_t bit = 0;
            if (ev.button.button == SDL_BUTTON_LEFT) bit = 0x01;
            else if (ev.button.button == SDL_BUTTON_RIGHT) bit = 0x02;
            else if (ev.button.button == SDL_BUTTON_MIDDLE) bit = 0x04;
            if (bit == 0) {
                return false;
            }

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
                    MouseInputEvent mev{};
                    mev.buttons = mask;
                    mev.relative = 1;
                    onMouse_(mev);
                    return true;
                }
            }
            return false;
        }

        case SDL_MOUSEWHEEL: {
            if (!streamingNoOverlay) {
                return false;
            }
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
                MouseInputEvent mev{};
                mev.wheelX = ev.wheel.x * 120;
                mev.wheelY = ev.wheel.y * 120;
                mev.buttons = mask;
                mev.relative = 1;
                onMouse_(mev);
                return true;
            }
            return false;
        }

        default:
            return false;
    }
}

GamepadState SdlInputManager::buildVirtualKbmGamepad() const {
    std::lock_guard<std::mutex> lock(kbmMutex_);

    GamepadState gp{};
    gp.index = 0;
    gp.connected = true;

    const auto pressed = [&](SDL_Scancode sc) -> bool {
        return sc >= 0 && sc < SDL_NUM_SCANCODES && scancodeDown_[static_cast<size_t>(sc)];
    };

    float lx = 0.0f;
    float ly = 0.0f;
    if (pressed(SDL_SCANCODE_W)) ly += 1.0f;
    if (pressed(SDL_SCANCODE_S)) ly -= 1.0f;
    if (pressed(SDL_SCANCODE_D)) lx += 1.0f;
    if (pressed(SDL_SCANCODE_A)) lx -= 1.0f;
    const float lLen = std::hypot(lx, ly);
    if (lLen > 1.0f) {
        lx /= lLen;
        ly /= lLen;
    }
    gp.leftThumbX = lx;
    gp.leftThumbY = ly;

    const float sens = std::clamp(inputSettings_.mouseSensitivity, 0.1f, 5.0f) * 0.045f;
    gp.rightThumbX = std::clamp(kbmMouseDeltaX_ * sens, -1.0f, 1.0f);
    gp.rightThumbY = std::clamp(-kbmMouseDeltaY_ * sens, -1.0f, 1.0f);

    gp.a = pressed(SDL_SCANCODE_SPACE);
    gp.b = pressed(SDL_SCANCODE_LCTRL) || pressed(SDL_SCANCODE_RCTRL) || pressed(SDL_SCANCODE_C);
    gp.x = pressed(SDL_SCANCODE_R);
    gp.y = pressed(SDL_SCANCODE_E) || pressed(SDL_SCANCODE_F);
    gp.leftShoulder = pressed(SDL_SCANCODE_Q);
    gp.rightShoulder = pressed(SDL_SCANCODE_TAB);
    gp.menu = pressed(SDL_SCANCODE_ESCAPE);
    gp.view = pressed(SDL_SCANCODE_M);
    gp.leftThumb = pressed(SDL_SCANCODE_LSHIFT) || pressed(SDL_SCANCODE_RSHIFT);
    gp.rightThumb = ((mouseButtonsMask_ & 0x04) != 0) || pressed(SDL_SCANCODE_V);

    gp.dpadUp = pressed(SDL_SCANCODE_UP);
    gp.dpadDown = pressed(SDL_SCANCODE_DOWN);
    gp.dpadLeft = pressed(SDL_SCANCODE_LEFT);
    gp.dpadRight = pressed(SDL_SCANCODE_RIGHT);

    gp.rightTrigger = ((mouseButtonsMask_ & 0x01) != 0) ? 1.0f : 0.0f;
    gp.leftTrigger = ((mouseButtonsMask_ & 0x02) != 0) ? 1.0f : 0.0f;
    return gp;
}

void SdlInputManager::processSteamDeckChords(uint8_t slotIndex,
                                             GamepadState& gp,
                                             uint64_t nowMs,
                                             std::vector<HotkeyAction>& outFired) {
    if (slotIndex >= chords_.size()) {
        return;
    }
    auto& tracker = chords_[slotIndex];

    // Steam Deck Controller Chords (View/Back as modifier):
    //   Back (View) + Start (Menu)        -> ToggleOverlay
    //   Back (View) + LeftShoulder (LB)   -> XboxGuide
    //   Back (View) + RightShoulder (RB)  -> TogglePerfHud
    //   Back (View) + Y                   -> Screenshot
    //   Back (View) + X                   -> RequestKeyframe
    HotkeyAction candidate = HotkeyAction::None;
    if (gp.view) {
        if (gp.menu) candidate = HotkeyAction::ToggleOverlay;
        else if (gp.leftShoulder) candidate = HotkeyAction::XboxGuide;
        else if (gp.rightShoulder) candidate = HotkeyAction::TogglePerfHud;
        else if (gp.y) candidate = HotkeyAction::Screenshot;
        else if (gp.x) candidate = HotkeyAction::RequestKeyframe;
    }

    auto suppressChordButtons = [&](HotkeyAction act) {
        gp.view = false;
        switch (act) {
            case HotkeyAction::ToggleOverlay:   gp.menu = false; break;
            case HotkeyAction::XboxGuide:       gp.leftShoulder = false; break;
            case HotkeyAction::TogglePerfHud:   gp.rightShoulder = false; break;
            case HotkeyAction::Screenshot:      gp.y = false; break;
            case HotkeyAction::RequestKeyframe: gp.x = false; break;
            default: break;
        }
    };

    if (candidate != HotkeyAction::None) {
        // Suppress both modifier and secondary button from leaking to Xbox while chord is held
        suppressChordButtons(candidate);

        if (tracker.activeChord != candidate) {
            tracker.activeChord = candidate;
            tracker.holdStartMs = nowMs;
            tracker.firedForCurrentHold = false;
        } else if (!tracker.firedForCurrentHold &&
                   (nowMs - tracker.holdStartMs) >= kChordHoldMs &&
                   (nowMs - tracker.lastFireMs) >= kChordCooldownMs) {
            tracker.firedForCurrentHold = true;
            tracker.suppressUntilRelease = true;
            tracker.lastFireMs = nowMs;
            outFired.push_back(candidate);
        }
        return;
    }

    // After a chord fires, keep suppressing residual View/secondary button until both are released
    if (tracker.suppressUntilRelease) {
        const bool anyChordBtnStillHeld =
            gp.view ||
            (tracker.activeChord == HotkeyAction::ToggleOverlay && gp.menu) ||
            (tracker.activeChord == HotkeyAction::XboxGuide && gp.leftShoulder) ||
            (tracker.activeChord == HotkeyAction::TogglePerfHud && gp.rightShoulder) ||
            (tracker.activeChord == HotkeyAction::Screenshot && gp.y) ||
            (tracker.activeChord == HotkeyAction::RequestKeyframe && gp.x);

        if (anyChordBtnStillHeld) {
            suppressChordButtons(tracker.activeChord);
            return;
        }
        tracker.suppressUntilRelease = false;
    }

    tracker.activeChord = HotkeyAction::None;
    tracker.firedForCurrentHold = false;
}

std::vector<GamepadState> SdlInputManager::pollGamepads() {
    InputSettings settings;
    {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        settings = inputSettings_;
    }

    std::vector<GamepadState> gamepads;
    gamepads.reserve(4);
    std::vector<HotkeyAction> firedChords;

    const uint64_t nowMs = steadyNowMs();
    const bool overlayOpen = overlayOpen_.load();

    {
        std::lock_guard<std::mutex> lock(controllerMutex_);
        for (size_t i = 0; i < slots_.size(); ++i) {
            SDL_GameController* ctrl = slots_[i].controller;
            if (!ctrl || !SDL_GameControllerGetAttached(ctrl)) {
                continue;
            }

            GamepadState gp{};
            gp.index = static_cast<uint8_t>(i);
            gp.connected = true;

            gp.nexus = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_GUIDE) != 0);
            gp.menu = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_START) != 0);
            gp.view = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_BACK) != 0);
            gp.a = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_A) != 0);
            gp.b = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_B) != 0);
            gp.x = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_X) != 0);
            gp.y = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_Y) != 0);
            gp.dpadUp = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_UP) != 0);
            gp.dpadDown = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_DOWN) != 0);
            gp.dpadLeft = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_LEFT) != 0);
            gp.dpadRight = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) != 0);
            gp.leftShoulder = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_LEFTSHOULDER) != 0);
            gp.rightShoulder = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) != 0);
            gp.leftThumb = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_LEFTSTICK) != 0);
            gp.rightThumb = (SDL_GameControllerGetButton(ctrl, SDL_CONTROLLER_BUTTON_RIGHTSTICK) != 0);

            // SDL2 Y-axis is negative=UP, positive=DOWN; GamepadState expects +1=UP
            const float rawLX = std::clamp(static_cast<float>(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_LEFTX)) / 32767.0f, -1.0f, 1.0f);
            const float rawLY = std::clamp(-static_cast<float>(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_LEFTY)) / 32767.0f, -1.0f, 1.0f);
            const float rawRX = std::clamp(static_cast<float>(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_RIGHTX)) / 32767.0f, -1.0f, 1.0f);
            const float rawRY = std::clamp(-static_cast<float>(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_RIGHTY)) / 32767.0f, -1.0f, 1.0f);

            applyRadialDeadzone(rawLX, rawLY, settings.leftStickDeadzone, gp.leftThumbX, gp.leftThumbY);
            applyRadialDeadzone(rawRX, rawRY, settings.rightStickDeadzone, gp.rightThumbX, gp.rightThumbY);

            const float rawLT = std::clamp(static_cast<float>(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERLEFT)) / 32767.0f, 0.0f, 1.0f);
            const float rawRT = std::clamp(static_cast<float>(SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) / 32767.0f, 0.0f, 1.0f);
            gp.leftTrigger = applyDeadzone(rawLT, settings.triggerDeadzone);
            gp.rightTrigger = applyDeadzone(rawRT, settings.triggerDeadzone);

            processSteamDeckChords(static_cast<uint8_t>(i), gp, nowMs, firedChords);

            // While the in-stream overlay drawer is open, send neutral gamepad state to Xbox
            // (chords above still work so Back+Start toggles the drawer closed!)
            if (overlayOpen) {
                GamepadState neutral{};
                neutral.index = gp.index;
                neutral.connected = true;
                gamepads.push_back(neutral);
            } else {
                gamepads.push_back(gp);
            }
        }
    }

    // Invoke chord callbacks outside controllerMutex_ to avoid lock inversion
    if (onHotkey_) {
        for (HotkeyAction action : firedChords) {
            onHotkey_(action);
        }
    }

    if (streamingActive_.load() && !overlayOpen && settings.enableKbmVirtualGamepad) {
        GamepadState vpad = buildVirtualKbmGamepad();
        {
            std::lock_guard<std::mutex> lock(kbmMutex_);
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

void SdlInputManager::applyRumble(const RumbleCommand& cmd) {
    if (cmd.gamepadIndex >= 4) {
        return;
    }

    InputSettings settings;
    {
        std::lock_guard<std::mutex> lock(kbmMutex_);
        settings = inputSettings_;
    }

    std::lock_guard<std::mutex> lock(controllerMutex_);
    auto& slot = slots_[cmd.gamepadIndex];
    if (!slot.controller) {
        return;
    }

    if (!settings.enableRumble) {
        SDL_GameControllerRumble(slot.controller, 0, 0, 0);
#if SDL_VERSION_ATLEAST(2, 0, 14)
        SDL_GameControllerRumbleTriggers(slot.controller, 0, 0, 0);
#endif
        return;
    }

    const float strength = std::clamp(settings.rumbleStrength, 0.0f, 2.0f);
    float left = std::clamp(cmd.leftMotor, 0.0f, 1.0f);
    float right = std::clamp(cmd.rightMotor, 0.0f, 1.0f);
    const float leftTrig = std::clamp(cmd.leftTrigger, 0.0f, 1.0f);
    const float rightTrig = std::clamp(cmd.rightTrigger, 0.0f, 1.0f);
    const uint32_t durationMs = (cmd.durationMs > 0) ? static_cast<uint32_t>(cmd.durationMs) : 250u;

    bool triggerRumbleHandled = false;
    if (settings.enableImpulseTriggers) {
#if SDL_VERSION_ATLEAST(2, 0, 14)
        const auto ltU16 = static_cast<Uint16>(std::lrintf(std::clamp(leftTrig * strength, 0.0f, 1.0f) * 65535.0f));
        const auto rtU16 = static_cast<Uint16>(std::lrintf(std::clamp(rightTrig * strength, 0.0f, 1.0f) * 65535.0f));
        if (SDL_GameControllerRumbleTriggers(slot.controller, ltU16, rtU16, durationMs) == 0) {
            triggerRumbleHandled = true;
            slot.supportsTriggerRumble = true;
        }
#endif
        if (!triggerRumbleHandled) {
            // Gently blend impulse trigger feedback into the high-frequency motor on controllers without trigger motors
            const float triggerPeak = std::max(leftTrig, rightTrig);
            right = std::clamp(right + triggerPeak * 0.35f, 0.0f, 1.0f);
        }
    }

    const auto lowFreq = static_cast<Uint16>(std::lrintf(std::clamp(left * strength, 0.0f, 1.0f) * 65535.0f));
    const auto highFreq = static_cast<Uint16>(std::lrintf(std::clamp(right * strength, 0.0f, 1.0f) * 65535.0f));
    SDL_GameControllerRumble(slot.controller, lowFreq, highFreq, durationMs);
}

void SdlInputManager::tickRumbleDecay() {
    // SDL2 GameControllerRumble / RumbleTriggers natively auto-stop after durationMs.
}

} // namespace xcited
