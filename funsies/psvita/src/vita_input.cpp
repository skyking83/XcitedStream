#include "vita_input.h"

#include <psp2/ctrl.h>
#include <psp2/touch.h>

#include <algorithm>
#include <cmath>

namespace xcited::vita {

namespace {
float normalizeStick(uint8_t raw, float deadzone, bool invert) {
    float v = (static_cast<float>(raw) - 127.5f) / 127.5f;
    if (invert) v = -v;
    if (std::fabs(v) < deadzone) return 0.0f;
    const float sign = (v < 0.0f) ? -1.0f : 1.0f;
    const float mag = (std::fabs(v) - deadzone) / (1.0f - deadzone);
    return std::clamp(sign * mag, -1.0f, 1.0f);
}
} // namespace

void VitaInput::init() {
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchEnableTouchForce(SCE_TOUCH_PORT_FRONT);
    sceTouchEnableTouchForce(SCE_TOUCH_PORT_BACK);
}

void VitaInput::poll(TouchShoulderMode touchMode, float stickDeadzone) {
    SceCtrlData pad{};
    sceCtrlPeekBufferPositive(0, &pad, 1);

    const uint32_t cur = pad.buttons;
    const uint32_t newly = cur & (~prevButtons_);

    pressed_ = {};
    pressed_.up       = (newly & SCE_CTRL_UP) != 0;
    pressed_.down     = (newly & SCE_CTRL_DOWN) != 0;
    pressed_.left     = (newly & SCE_CTRL_LEFT) != 0;
    pressed_.right    = (newly & SCE_CTRL_RIGHT) != 0;
    pressed_.cross    = (newly & SCE_CTRL_CROSS) != 0;
    pressed_.circle   = (newly & SCE_CTRL_CIRCLE) != 0;
    pressed_.square   = (newly & SCE_CTRL_SQUARE) != 0;
    pressed_.triangle = (newly & SCE_CTRL_TRIANGLE) != 0;
    pressed_.l1       = (newly & SCE_CTRL_LTRIGGER) != 0;
    pressed_.r1       = (newly & SCE_CTRL_RTRIGGER) != 0;
    pressed_.start    = (newly & SCE_CTRL_START) != 0;
    pressed_.select   = (newly & SCE_CTRL_SELECT) != 0;

    // In-stream combos using SELECT as modifier
    const bool selectHeld = (cur & SCE_CTRL_SELECT) != 0;
    const bool comboOverlay = selectHeld && ((cur & SCE_CTRL_START) != 0);
    const bool comboGuide   = selectHeld && ((cur & SCE_CTRL_LTRIGGER) != 0);
    const bool comboHud     = selectHeld && ((cur & SCE_CTRL_RTRIGGER) != 0);

    pressed_.toggleOverlay = comboOverlay && !prevComboOverlay_;
    pressed_.xboxGuide     = comboGuide && !prevComboGuide_;
    pressed_.togglePerfHud = comboHud && !prevComboHud_;

    prevComboOverlay_ = comboOverlay;
    prevComboGuide_   = comboGuide;
    prevComboHud_     = comboHud;
    prevButtons_      = cur;

    // Sample Touchpad (Rear or Front corners) for L2 / R2 / L3 / R3
    touchL2_ = touchR2_ = touchL3_ = touchR3_ = false;
    SceTouchData touch{};
    const SceUInt32 port = (touchMode == TouchShoulderMode::RearTouch4Zone)
                               ? SCE_TOUCH_PORT_BACK
                               : SCE_TOUCH_PORT_FRONT;
    if (sceTouchPeek(port, &touch, 1) >= 0) {
        for (int i = 0; i < touch.reportNum; ++i) {
            // Vita touch coordinate space is 1920 x 1088 (rear usable ~108..890 vertically)
            const int tx = touch.report[i].x;
            const int ty = touch.report[i].y;
            if (touchMode == TouchShoulderMode::RearTouch4Zone) {
                const bool isLeft = (tx < 960);
                const bool isTop  = (ty < 544);
                if (isLeft && isTop) touchL2_ = true;
                else if (!isLeft && isTop) touchR2_ = true;
                else if (isLeft && !isTop) touchL3_ = true;
                else touchR3_ = true;
            } else {
                // Front corners only so center touch doesn't accidentally fire triggers
                const bool leftEdge  = (tx < 420);
                const bool rightEdge = (tx > 1500);
                const bool topHalf   = (ty < 544);
                if (leftEdge && topHalf) touchL2_ = true;
                else if (rightEdge && topHalf) touchR2_ = true;
                else if (leftEdge && !topHalf) touchL3_ = true;
                else if (rightEdge && !topHalf) touchR3_ = true;
            }
        }
    }

    // Build Xbox GamepadState (suppress Select/Start/L/R while holding a Vita combo)
    GamepadState gp{};
    gp.index = 0;
    gp.connected = true;

    gp.a = (cur & SCE_CTRL_CROSS) != 0;
    gp.b = (cur & SCE_CTRL_CIRCLE) != 0;
    gp.x = (cur & SCE_CTRL_SQUARE) != 0;
    gp.y = (cur & SCE_CTRL_TRIANGLE) != 0;

    gp.dpadUp    = (cur & SCE_CTRL_UP) != 0;
    gp.dpadDown  = (cur & SCE_CTRL_DOWN) != 0;
    gp.dpadLeft  = (cur & SCE_CTRL_LEFT) != 0;
    gp.dpadRight = (cur & SCE_CTRL_RIGHT) != 0;

    const bool anyCombo = comboOverlay || comboGuide || comboHud;
    gp.leftShoulder  = !anyCombo && ((cur & SCE_CTRL_LTRIGGER) != 0);
    gp.rightShoulder = !anyCombo && ((cur & SCE_CTRL_RTRIGGER) != 0);
    gp.menu          = !anyCombo && ((cur & SCE_CTRL_START) != 0);
    gp.view          = !anyCombo && ((cur & SCE_CTRL_SELECT) != 0);

    gp.leftTrigger  = touchL2_ ? 1.0f : 0.0f;
    gp.rightTrigger = touchR2_ ? 1.0f : 0.0f;
    gp.leftThumb    = touchL3_;
    gp.rightThumb   = touchR3_;

    // Xbox +Y is UP; Vita stick Y=0 is UP, 255 is DOWN -> invert Y!
    gp.leftThumbX  = normalizeStick(pad.lx, stickDeadzone, false);
    gp.leftThumbY  = normalizeStick(pad.ly, stickDeadzone, true);
    gp.rightThumbX = normalizeStick(pad.rx, stickDeadzone, false);
    gp.rightThumbY = normalizeStick(pad.ry, stickDeadzone, true);

    gamepad_ = gp;
}

} // namespace xcited::vita
