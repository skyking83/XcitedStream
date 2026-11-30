#pragma once

#include "core/types.h"
#include <cstdint>

namespace xcited::vita {

enum class TouchShoulderMode {
    RearTouch4Zone,   // Rear touchpad top=L2/R2, bottom=L3/R3
    FrontCorners4Zone // Front touchscreen 4 corners = L2/R2/L3/R3
};

struct VitaButtonEdges {
    bool up = false;
    bool down = false;
    bool left = false;
    bool right = false;
    bool cross = false;
    bool circle = false;
    bool square = false;
    bool triangle = false;
    bool l1 = false;
    bool r1 = false;
    bool start = false;
    bool select = false;

    // In-stream hotkeys (Select + Start / L / R)
    bool toggleOverlay = false;
    bool xboxGuide = false;
    bool togglePerfHud = false;
};

class VitaInput {
public:
    void init();
    void poll(TouchShoulderMode touchMode, float stickDeadzone = 0.12f);

    const GamepadState& gamepad() const { return gamepad_; }
    const VitaButtonEdges& pressed() const { return pressed_; }

    // Active touch zone indicators for optional subtle HUD display
    bool touchL2() const { return touchL2_; }
    bool touchR2() const { return touchR2_; }
    bool touchL3() const { return touchL3_; }
    bool touchR3() const { return touchR3_; }

private:
    uint32_t prevButtons_ = 0;
    bool prevComboOverlay_ = false;
    bool prevComboGuide_ = false;
    bool prevComboHud_ = false;

    GamepadState gamepad_{};
    VitaButtonEdges pressed_{};

    bool touchL2_ = false;
    bool touchR2_ = false;
    bool touchL3_ = false;
    bool touchR3_ = false;
};

} // namespace xcited::vita
