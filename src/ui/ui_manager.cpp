#include "ui/ui_manager.h"
#include "core/config.h"
#include "core/logger.h"

#include <imgui.h>
#ifdef _WIN32
#include "resource.h"
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>
#include <shellapi.h>
#include <wincodec.h>
#elif defined(__ANDROID__)
#include "platform/android/android_bridge.h"
#include <imgui_impl_opengl3.h>
#include <cstdlib>
#else
#include <imgui_impl_sdl2.h>
#include <imgui_impl_opengl3.h>
#include <SDL2/SDL.h>
#include <cstdlib>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>

#ifdef _WIN32
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

namespace xcited {

namespace {

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#endif

// ============================================================================
// Windows 11 Fluent Dark + Xbox Emerald Design System Palette
// ============================================================================
constexpr ImVec4 kColCanvas       = ImVec4(0.043f, 0.055f, 0.071f, 1.00f); // #0B0E12
constexpr ImVec4 kColSidebar      = ImVec4(0.059f, 0.075f, 0.098f, 1.00f); // #0F1319
constexpr ImVec4 kColCard         = ImVec4(0.086f, 0.106f, 0.137f, 1.00f); // #161B23
constexpr ImVec4 kColCardHover    = ImVec4(0.110f, 0.137f, 0.176f, 1.00f); // #1C232D
constexpr ImVec4 kColSurface      = ImVec4(0.067f, 0.082f, 0.106f, 1.00f); // #11151B
constexpr ImVec4 kColControlBg    = ImVec4(0.125f, 0.153f, 0.196f, 1.00f); // #202732
constexpr ImVec4 kColControlHover = ImVec4(0.165f, 0.200f, 0.255f, 1.00f); // #2A3341

constexpr ImVec4 kColEmerald      = ImVec4(0.086f, 0.639f, 0.290f, 1.00f); // #16A34A
constexpr ImVec4 kColEmeraldHi    = ImVec4(0.133f, 0.820f, 0.392f, 1.00f); // #22D164
constexpr ImVec4 kColEmeraldDeep  = ImVec4(0.063f, 0.486f, 0.063f, 1.00f); // #107C10
constexpr ImVec4 kColEmeraldTint  = ImVec4(0.086f, 0.639f, 0.290f, 0.16f);

constexpr ImVec4 kColTextPrimary  = ImVec4(0.953f, 0.965f, 0.980f, 1.00f); // #F3F6FA
constexpr ImVec4 kColTextMuted    = ImVec4(0.569f, 0.620f, 0.690f, 1.00f); // #919EB0
constexpr ImVec4 kColTextSubtle   = ImVec4(0.412f, 0.459f, 0.529f, 1.00f); // #697587

constexpr ImVec4 kColBorder       = ImVec4(1.000f, 1.000f, 1.000f, 0.085f);
constexpr ImVec4 kColBorderStrong = ImVec4(1.000f, 1.000f, 1.000f, 0.150f);
constexpr ImVec4 kColHairline     = ImVec4(1.000f, 1.000f, 1.000f, 0.055f);

constexpr ImVec4 kColInfo         = ImVec4(0.220f, 0.741f, 0.973f, 1.00f); // #38BDF8
constexpr ImVec4 kColWarn         = ImVec4(0.961f, 0.698f, 0.212f, 1.00f); // #F5B236
constexpr ImVec4 kColDanger       = ImVec4(0.937f, 0.267f, 0.267f, 1.00f); // #EF4444
constexpr ImVec4 kColPurple       = ImVec4(0.659f, 0.478f, 0.969f, 1.00f); // #A87AF7

double monotonicNowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void openUrlOrPath(const std::string& target) {
    if (target.empty()) return;
#ifdef _WIN32
    ShellExecuteA(nullptr, "open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__ANDROID__)
    androidOpenUrl(target);
#elif defined(__APPLE__)
    std::string cmd = "open '" + target + "' >/dev/null 2>&1 &";
    int rc = std::system(cmd.c_str());
    (void)rc;
#else
    // Safe background launch on Linux desktop (no-op if no desktop handler in Game Mode)
    std::string cmd = "xdg-open '" + target + "' >/dev/null 2>&1 &";
    int rc = std::system(cmd.c_str());
    (void)rc;
#endif
}

void drawQrCodeWidget(const QrMatrix& qr, float pixelSize) {
    if (!qr.valid()) return;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(pixelSize, pixelSize));

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const int quiet = 2;
    const int totalMods = qr.size + quiet * 2;
    const float modSz = pixelSize / static_cast<float>(totalMods);

    // Crisp white rounded quiet-zone card so phone cameras lock on instantaneously
    dl->AddRectFilled(pos, ImVec2(pos.x + pixelSize, pos.y + pixelSize), IM_COL32(250, 252, 255, 255), 8.0f);
    for (int y = 0; y < qr.size; ++y) {
        for (int x = 0; x < qr.size; ++x) {
            if (qr.get(x, y)) {
                const float x0 = pos.x + static_cast<float>(x + quiet) * modSz;
                const float y0 = pos.y + static_cast<float>(y + quiet) * modSz;
                dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + modSz + 0.35f, y0 + modSz + 0.35f),
                                  IM_COL32(11, 14, 18, 255));
            }
        }
    }
}

ImU32 toU32(const ImVec4& c, float alphaMul = 1.0f) {
    return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alphaMul));
}

[[maybe_unused]] bool detectSteamDeckHandheld() {
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
    auto envTruthy = [](const char* name) {
        const char* v = std::getenv(name);
        return v && *v && std::string(v) != "0";
    };
    if (envTruthy("GAMESCOPE_WAYLAND_DISPLAY") || envTruthy("SteamGamepadUI")) {
        return true;
    }
    std::ifstream f("/sys/class/dmi/id/product_name");
    std::string prod;
    if (std::getline(f, prod)) {
        std::transform(prod.begin(), prod.end(), prod.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (prod.find("jupiter") != std::string::npos ||
            prod.find("galileo") != std::string::npos ||
            prod.find("rog ally") != std::string::npos ||
            prod.find("legion go") != std::string::npos ||
            prod.find("ayaneo") != std::string::npos ||
            prod.find("claw") != std::string::npos) {
            return true;
        }
    }
#endif
    return false;
}

void drawFocusRing(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float rounding) {
    // Soft outer emerald halo + crisp 2.5px focus ring for unmistakable controller navigation
    dl->AddRectFilled(ImVec2(p0.x - 4.0f, p0.y - 4.0f), ImVec2(p1.x + 4.0f, p1.y + 4.0f),
                      ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, 0.18f)), rounding + 4.0f);
    dl->AddRect(ImVec2(p0.x - 1.5f, p0.y - 1.5f), ImVec2(p1.x + 1.5f, p1.y + 1.5f),
                toU32(kColEmeraldHi), rounding + 1.5f, 0, 2.5f);
}

void drawBumperChip(const char* label, ImFont* fontSmall) {
    if (fontSmall) ImGui::PushFont(fontSmall);
    const ImVec2 sz = ImGui::CalcTextSize(label);
    const float padX = 9.0f;
    const float padY = 4.0f;
    const ImVec2 chipSz(sz.x + padX * 2.0f, sz.y + padY * 2.0f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(chipSz);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + chipSz.x, pos.y + chipSz.y),
                      toU32(ImVec4(0.16f, 0.20f, 0.26f, 1.0f)), 7.0f);
    dl->AddRect(pos, ImVec2(pos.x + chipSz.x, pos.y + chipSz.y),
                toU32(kColBorderStrong), 7.0f, 0, 1.2f);
    dl->AddText(ImVec2(pos.x + padX, pos.y + padY), toU32(kColTextPrimary), label);
    if (fontSmall) ImGui::PopFont();
}

void drawControllerHintItem(const char* keyLabel, const char* desc, const ImVec4& capBg, const ImVec4& capText, ImFont* fontSmall) {
    if (fontSmall) ImGui::PushFont(fontSmall);
    const ImVec2 keySz = ImGui::CalcTextSize(keyLabel);
    const ImVec2 descSz = ImGui::CalcTextSize(desc);
    const float padX = (keySz.x <= 14.0f) ? 8.0f : 8.0f;
    const float capH = std::max(22.0f, keySz.y + 5.0f);
    const float capW = std::max(capH, keySz.x + padX * 2.0f);
    const float totalW = capW + 7.0f + descSz.x;
    const float rowH = std::max(capH, descSz.y);

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(totalW, rowH));
    ImDrawList* dl = ImGui::GetWindowDrawList();

    const float capY = pos.y + (rowH - capH) * 0.5f;
    const float rounding = (capW <= capH + 2.0f) ? (capH * 0.5f) : 6.0f;
    dl->AddRectFilled(ImVec2(pos.x, capY), ImVec2(pos.x + capW, capY + capH), toU32(capBg), rounding);
    dl->AddRect(ImVec2(pos.x, capY), ImVec2(pos.x + capW, capY + capH),
                ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.20f)), rounding, 0, 1.0f);
    dl->AddText(ImVec2(pos.x + (capW - keySz.x) * 0.5f, capY + (capH - keySz.y) * 0.5f),
                toU32(capText), keyLabel);
    dl->AddText(ImVec2(pos.x + capW + 7.0f, pos.y + (rowH - descSz.y) * 0.5f),
                toU32(kColTextMuted), desc);
    if (fontSmall) ImGui::PopFont();
}

void applyRightStickScroll() {
    const ImGuiIO& io = ImGui::GetIO();
    const float down = io.KeysData[ImGuiKey_GamepadRStickDown - ImGuiKey_NamedKey_BEGIN].AnalogValue;
    const float up = io.KeysData[ImGuiKey_GamepadRStickUp - ImGuiKey_NamedKey_BEGIN].AnalogValue;
    const float axis = down - up;
    if (std::fabs(axis) > 0.18f) {
        const float dt = std::clamp(io.DeltaTime, 0.001f, 0.05f);
        const float maxY = ImGui::GetScrollMaxY();
        if (maxY > 0.0f) {
            const float nextY = std::clamp(ImGui::GetScrollY() + axis * 720.0f * dt, 0.0f, maxY);
            ImGui::SetScrollY(nextY);
        }
    }
}

// ============================================================================
// Crisp Anti-Aliased Vector Icons (ImDrawList — zero font glyph dependency)
// ============================================================================
void drawIconConsole(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    // Minimal Xbox Series X tower silhouette
    const float w = r * 1.15f;
    const float h = r * 1.65f;
    ImVec2 p0(center.x - w * 0.5f, center.y - h * 0.5f);
    ImVec2 p1(center.x + w * 0.5f, center.y + h * 0.5f);
    dl->AddRect(p0, p1, col, 2.5f, 0, 1.6f);
    // Power button dot near top-left
    dl->AddCircleFilled(ImVec2(p0.x + w * 0.28f, p0.y + h * 0.24f), r * 0.14f, col);
    // Disc slot vertical slit near bottom-left
    dl->AddLine(ImVec2(p0.x + w * 0.28f, p0.y + h * 0.54f),
                ImVec2(p0.x + w * 0.28f, p0.y + h * 0.80f), col, 1.5f);
}

void drawIconSettings(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    // Clean sliders icon (2 horizontal bars with circular knobs)
    const float x0 = center.x - r * 0.85f;
    const float x1 = center.x + r * 0.85f;
    const float y0 = center.y - r * 0.38f;
    const float y1 = center.y + r * 0.38f;
    dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y0), col, 1.6f);
    dl->AddLine(ImVec2(x0, y1), ImVec2(x1, y1), col, 1.6f);
    dl->AddCircleFilled(ImVec2(center.x + r * 0.28f, y0), r * 0.26f, col);
    dl->AddCircleFilled(ImVec2(center.x - r * 0.28f, y1), r * 0.26f, col);
}

void drawIconLogs(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    // Terminal prompt `>_` inside rounded frame
    ImVec2 p0(center.x - r * 0.88f, center.y - r * 0.70f);
    ImVec2 p1(center.x + r * 0.88f, center.y + r * 0.70f);
    dl->AddRect(p0, p1, col, 2.5f, 0, 1.5f);
    dl->AddLine(ImVec2(center.x - r * 0.48f, center.y - r * 0.24f),
                ImVec2(center.x - r * 0.16f, center.y), col, 1.6f);
    dl->AddLine(ImVec2(center.x - r * 0.16f, center.y),
                ImVec2(center.x - r * 0.48f, center.y + r * 0.24f), col, 1.6f);
    dl->AddLine(ImVec2(center.x + r * 0.04f, center.y + r * 0.24f),
                ImVec2(center.x + r * 0.48f, center.y + r * 0.24f), col, 1.6f);
}

void drawIconPlay(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    ImVec2 a(center.x - r * 0.40f, center.y - r * 0.56f);
    ImVec2 b(center.x - r * 0.40f, center.y + r * 0.56f);
    ImVec2 c(center.x + r * 0.62f, center.y);
    dl->AddTriangleFilled(a, b, c, col);
}

void drawIconGuide(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    dl->AddCircle(center, r * 0.78f, col, 20, 1.7f);
    const float s = r * 0.36f;
    dl->AddLine(ImVec2(center.x - s, center.y - s), ImVec2(center.x + s, center.y + s), col, 1.8f);
    dl->AddLine(ImVec2(center.x + s, center.y - s), ImVec2(center.x - s, center.y + s), col, 1.8f);
}

void drawIconKeyframe(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    // Refresh arc + arrowhead
    dl->PathArcTo(center, r * 0.68f, -2.5f, 1.8f, 18);
    dl->PathStroke(col, 0, 1.7f);
    ImVec2 tip(center.x + r * 0.64f, center.y - r * 0.32f);
    dl->AddTriangleFilled(
        ImVec2(tip.x - r * 0.34f, tip.y - r * 0.10f),
        ImVec2(tip.x + r * 0.08f, tip.y - r * 0.38f),
        ImVec2(tip.x + r * 0.08f, tip.y + r * 0.16f),
        col);
}

void drawIconCamera(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    ImVec2 p0(center.x - r * 0.82f, center.y - r * 0.48f);
    ImVec2 p1(center.x + r * 0.82f, center.y + r * 0.62f);
    dl->AddRect(p0, p1, col, 2.5f, 0, 1.6f);
    dl->AddCircle(ImVec2(center.x, center.y + r * 0.07f), r * 0.30f, col, 16, 1.6f);
    dl->AddLine(ImVec2(center.x - r * 0.32f, p0.y), ImVec2(center.x - r * 0.16f, p0.y - r * 0.24f), col, 1.5f);
    dl->AddLine(ImVec2(center.x - r * 0.16f, p0.y - r * 0.24f), ImVec2(center.x + r * 0.16f, p0.y - r * 0.24f), col, 1.5f);
    dl->AddLine(ImVec2(center.x + r * 0.16f, p0.y - r * 0.24f), ImVec2(center.x + r * 0.32f, p0.y), col, 1.5f);
}

void drawIconRecord(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    dl->AddCircle(center, r * 0.78f, col, 20, 1.6f);
    dl->AddCircleFilled(center, r * 0.38f, col, 16);
}

void drawIconFullscreen(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    const float s = r * 0.70f;
    const float a = r * 0.34f;
    // Four corner brackets
    dl->AddLine(ImVec2(center.x - s, center.y - s), ImVec2(center.x - s + a, center.y - s), col, 1.7f);
    dl->AddLine(ImVec2(center.x - s, center.y - s), ImVec2(center.x - s, center.y - s + a), col, 1.7f);
    dl->AddLine(ImVec2(center.x + s, center.y - s), ImVec2(center.x + s - a, center.y - s), col, 1.7f);
    dl->AddLine(ImVec2(center.x + s, center.y - s), ImVec2(center.x + s, center.y - s + a), col, 1.7f);
    dl->AddLine(ImVec2(center.x - s, center.y + s), ImVec2(center.x - s + a, center.y + s), col, 1.7f);
    dl->AddLine(ImVec2(center.x - s, center.y + s), ImVec2(center.x - s, center.y + s - a), col, 1.7f);
    dl->AddLine(ImVec2(center.x + s, center.y + s), ImVec2(center.x + s - a, center.y + s), col, 1.7f);
    dl->AddLine(ImVec2(center.x + s, center.y + s), ImVec2(center.x + s, center.y + s - a), col, 1.7f);
}

void drawIconMic(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    ImVec2 p0(center.x - r * 0.28f, center.y - r * 0.76f);
    ImVec2 p1(center.x + r * 0.28f, center.y + r * 0.14f);
    dl->AddRect(p0, p1, col, r * 0.26f, 0, 1.6f);
    dl->PathArcTo(ImVec2(center.x, center.y + r * 0.04f), r * 0.54f, 0.2f, 2.94f, 14);
    dl->PathStroke(col, 0, 1.6f);
    dl->AddLine(ImVec2(center.x, center.y + r * 0.58f), ImVec2(center.x, center.y + r * 0.84f), col, 1.6f);
    dl->AddLine(ImVec2(center.x - r * 0.34f, center.y + r * 0.84f), ImVec2(center.x + r * 0.34f, center.y + r * 0.84f), col, 1.6f);
}

void drawIconHud(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    // Mini sparkline inside rounded frame
    ImVec2 p0(center.x - r * 0.82f, center.y - r * 0.62f);
    ImVec2 p1(center.x + r * 0.82f, center.y + r * 0.62f);
    dl->AddRect(p0, p1, col, 2.5f, 0, 1.5f);
    ImVec2 pts[5] = {
        {center.x - r * 0.56f, center.y + r * 0.22f},
        {center.x - r * 0.24f, center.y - r * 0.18f},
        {center.x + r * 0.04f, center.y + r * 0.10f},
        {center.x + r * 0.30f, center.y - r * 0.28f},
        {center.x + r * 0.58f, center.y - r * 0.06f},
    };
    dl->AddPolyline(pts, 5, col, 0, 1.6f);
}

void drawIconPower(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    dl->PathArcTo(center, r * 0.68f, -1.10f, 4.24f, 18);
    dl->PathStroke(col, 0, 1.8f);
    dl->AddLine(ImVec2(center.x, center.y - r * 0.84f), ImVec2(center.x, center.y - r * 0.12f), col, 1.8f);
}

// ============================================================================
// Custom Fluent Dark Components
// ============================================================================
void drawPillBadge(const char* text, const ImVec4& bgColor, const ImVec4& textColor, const ImVec4* borderColor = nullptr) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 textSz = ImGui::CalcTextSize(text);
    const float padX = 9.0f;
    const float padY = 3.0f;
    const ImVec2 sz(textSz.x + padX * 2.0f, textSz.y + padY * 2.0f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(sz);

    const float rounding = sz.y * 0.5f;
    dl->AddRectFilled(pos, ImVec2(pos.x + sz.x, pos.y + sz.y), toU32(bgColor), rounding);
    if (borderColor) {
        dl->AddRect(pos, ImVec2(pos.x + sz.x, pos.y + sz.y), toU32(*borderColor), rounding, 0, 1.0f);
    }
    dl->AddText(ImVec2(pos.x + padX, pos.y + padY), toU32(textColor), text);
}

bool fluentPrimaryButton(const char* label, const ImVec2& size = ImVec2(0.0f, 38.0f), bool showPlayIcon = false) {
    ImGui::PushID(label);
    const ImVec2 textSz = ImGui::CalcTextSize(label);
    const float w = (size.x > 0.0f) ? size.x : ((size.x < 0.0f) ? ImGui::GetContentRegionAvail().x : (textSz.x + (showPlayIcon ? 50.0f : 32.0f)));
    const float h = (size.y > 0.0f) ? size.y : 38.0f;

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##btn", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();
    const bool held = ImGui::IsItemActive();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(pos.x + w, pos.y + h);
    const float rounding = 8.0f;

    // Subtle emerald glow halo on hover or bright focus ring on gamepad focus
    if (focused) {
        drawFocusRing(dl, pos, p1, rounding);
    } else if (hovered) {
        dl->AddRectFilled(ImVec2(pos.x - 2.0f, pos.y - 2.0f), ImVec2(p1.x + 2.0f, p1.y + 2.0f),
                          ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, 0.18f)), rounding + 2.0f);
    }

    ImU32 fillCol = held ? toU32(ImVec4(0.055f, 0.44f, 0.19f, 1.0f))
                         : ((hovered || focused) ? toU32(ImVec4(0.115f, 0.72f, 0.34f, 1.0f))
                                                 : toU32(ImVec4(0.082f, 0.59f, 0.26f, 1.0f)));
    dl->AddRectFilled(pos, p1, fillCol, rounding);
    // Subtle top highlight sheen clipped inside rounded top edge
    dl->AddRectFilled(ImVec2(pos.x + 1.0f, pos.y + 1.0f), ImVec2(p1.x - 1.0f, pos.y + h * 0.45f),
                      ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, (hovered || focused) ? 0.12f : 0.06f)),
                      rounding, ImDrawFlags_RoundCornersTop);
    if (!focused) {
        dl->AddRect(pos, p1, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, hovered ? 0.30f : 0.16f)), rounding, 0, 1.0f);
    }

    const float contentW = textSz.x + (showPlayIcon ? 20.0f : 0.0f);
    float curX = pos.x + (w - contentW) * 0.5f;
    if (showPlayIcon) {
        drawIconPlay(dl, ImVec2(curX + 6.0f, pos.y + h * 0.5f), 7.5f, IM_COL32(255, 255, 255, 255));
        curX += 20.0f;
    }
    dl->AddText(ImVec2(curX, pos.y + (h - textSz.y) * 0.5f), IM_COL32(255, 255, 255, 255), label);

    ImGui::PopID();
    return clicked;
}

bool fluentSecondaryButton(const char* label, const ImVec2& size = ImVec2(0.0f, 34.0f), bool danger = false) {
    ImGui::PushID(label);
    const ImVec2 textSz = ImGui::CalcTextSize(label);
    const float w = (size.x > 0.0f) ? size.x : ((size.x < 0.0f) ? ImGui::GetContentRegionAvail().x : (textSz.x + 26.0f));
    const float h = (size.y > 0.0f) ? size.y : 34.0f;

    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##sbtn", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();
    const bool held = ImGui::IsItemActive();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(pos.x + w, pos.y + h);
    const float rounding = 8.0f;

    ImVec4 bg = danger
                    ? (held ? ImVec4(0.45f, 0.11f, 0.11f, 1.0f)
                            : ((hovered || focused) ? ImVec4(0.68f, 0.17f, 0.17f, 1.0f) : ImVec4(0.50f, 0.13f, 0.13f, 0.85f)))
                    : (held ? ImVec4(0.11f, 0.13f, 0.17f, 1.0f)
                            : ((hovered || focused) ? kColControlHover : kColControlBg));
    ImVec4 bd = danger ? ImVec4(1.0f, 0.40f, 0.40f, hovered ? 0.45f : 0.22f)
                       : (hovered ? kColBorderStrong : kColBorder);

    if (focused) {
        drawFocusRing(dl, pos, p1, rounding);
    }
    dl->AddRectFilled(pos, p1, toU32(bg), rounding);
    if (!focused) {
        dl->AddRect(pos, p1, toU32(bd), rounding, 0, 1.0f);
    }
    dl->AddText(ImVec2(pos.x + (w - textSz.x) * 0.5f, pos.y + (h - textSz.y) * 0.5f),
                toU32(kColTextPrimary), label);

    ImGui::PopID();
    return clicked;
}

bool fluentToggleSwitch(const char* id, bool* value) {
    static std::unordered_map<ImGuiID, float> sAnim;

    const ImGuiID gid = ImGui::GetID(id);
    const float w = 48.0f;
    const float h = 26.0f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();

    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (clicked) {
        *value = !(*value);
    }
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();

    float& t = sAnim[gid];
    const float target = *value ? 1.0f : 0.0f;
    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.001f, 0.05f);
    t += (target - t) * std::min(1.0f, dt * 18.0f);
    if (std::fabs(target - t) < 0.005f) t = target;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float r = h * 0.5f;

    ImVec4 offBg = (hovered || focused) ? ImVec4(0.22f, 0.27f, 0.34f, 1.0f) : ImVec4(0.15f, 0.18f, 0.23f, 1.0f);
    ImVec4 onBg  = (hovered || focused) ? kColEmeraldHi : kColEmerald;
    ImVec4 track(
        offBg.x + (onBg.x - offBg.x) * t,
        offBg.y + (onBg.y - offBg.y) * t,
        offBg.z + (onBg.z - offBg.z) * t,
        1.0f);

    if (focused) {
        drawFocusRing(dl, pos, ImVec2(pos.x + w, pos.y + h), r);
    }
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), toU32(track), r);
    if (!focused) {
        dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h),
                    ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, *value ? 0.22f : 0.12f)), r, 0, 1.0f);
    }

    const float thumbR = 9.5f;
    const float thumbX = pos.x + r + t * (w - h);
    const float thumbY = pos.y + r;
    dl->AddCircleFilled(ImVec2(thumbX, thumbY + 1.0f), thumbR, IM_COL32(0, 0, 0, 75), 20);
    dl->AddCircleFilled(ImVec2(thumbX, thumbY), thumbR, IM_COL32(250, 252, 255, 255), 20);

    return clicked;
}

bool fluentSegmentedControl(const char* id, int* currentIdx, const char* const* labels, int count,
                            float totalWidth = 0.0f, float height = 34.0f, bool emeraldActive = true) {
    if (count <= 0) return false;
    ImGui::PushID(id);

    const float availW = ImGui::GetContentRegionAvail().x;
    const float w = (totalWidth > 0.0f) ? totalWidth : availW;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Outer pill container
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + height), toU32(kColSurface), 9.0f);
    dl->AddRect(pos, ImVec2(pos.x + w, pos.y + height), toU32(kColBorder), 9.0f, 0, 1.0f);

    const float pad = 3.0f;
    const float segW = (w - pad * 2.0f) / static_cast<float>(count);
    const float segH = height - pad * 2.0f;
    bool changed = false;

    for (int i = 0; i < count; ++i) {
        ImVec2 s0(pos.x + pad + segW * static_cast<float>(i), pos.y + pad);
        ImVec2 s1(s0.x + segW, s0.y + segH);
        ImGui::SetCursorScreenPos(s0);
        ImGui::PushID(i);
        const bool clicked = ImGui::InvisibleButton("##seg", ImVec2(segW, segH));
        const bool hovered = ImGui::IsItemHovered();
        const bool focused = ImGui::IsItemFocused();
        ImGui::PopID();

        if (clicked && *currentIdx != i) {
            *currentIdx = i;
            changed = true;
        }

        const bool active = (*currentIdx == i);
        if (active) {
            const ImVec4 fill = emeraldActive ? kColEmerald : ImVec4(0.18f, 0.22f, 0.28f, 1.0f);
            dl->AddRectFilled(s0, s1, toU32(fill), 6.5f);
            if (!focused) {
                dl->AddRect(s0, s1, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, emeraldActive ? 0.22f : 0.12f)), 6.5f, 0, 1.0f);
            }
        } else if (hovered || focused) {
            dl->AddRectFilled(s0, s1, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, focused ? 0.11f : 0.055f)), 6.5f);
        }
        if (focused) {
            drawFocusRing(dl, s0, s1, 6.5f);
        }

        const ImVec2 txtSz = ImGui::CalcTextSize(labels[i]);
        dl->AddText(ImVec2(s0.x + (segW - txtSz.x) * 0.5f, s0.y + (segH - txtSz.y) * 0.5f),
                    toU32(active ? kColTextPrimary : ((hovered || focused) ? kColTextPrimary : kColTextMuted)),
                    labels[i]);
    }

    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + height + ImGui::GetStyle().ItemSpacing.y));
    ImGui::PopID();
    return changed;
}

bool fluentSliderFloat(const char* id, float* val, float vMin, float vMax, const char* fmt, float width = 200.0f) {
    ImGui::PushID(id);
    const float h = 28.0f;
    const float labelSpace = 72.0f;
    const float trackW = std::max(80.0f, width - labelSpace);
    const ImVec2 pos = ImGui::GetCursorScreenPos();

    ImGui::InvisibleButton("##fsl", ImVec2(trackW, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();
    const bool active = ImGui::IsItemActive();

    bool changed = false;
    if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const float mx = ImGui::GetIO().MousePos.x;
        const float norm = std::clamp((mx - (pos.x + 8.0f)) / std::max(1.0f, trackW - 16.0f), 0.0f, 1.0f);
        const float nextVal = vMin + norm * (vMax - vMin);
        if (std::fabs(nextVal - *val) > 1e-4f) {
            *val = nextVal;
            changed = true;
        }
    }
    if (focused) {
        const float range = vMax - vMin;
        const float step = (range <= 0.5f) ? 0.02f : ((range <= 1.2f) ? 0.05f : 0.10f);
        const bool dec = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) ||
                         ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true);
        const bool inc = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) ||
                         ImGui::IsKeyPressed(ImGuiKey_RightArrow, true);
        if (dec || inc) {
            const float nextVal = std::clamp(*val + (inc ? step : -step), vMin, vMax);
            if (std::fabs(nextVal - *val) > 1e-4f) {
                *val = nextVal;
                changed = true;
            }
        }
    }

    const float norm = std::clamp((*val - vMin) / std::max(1e-5f, vMax - vMin), 0.0f, 1.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = pos.y + h * 0.5f;
    const float x0 = pos.x + 10.0f;
    const float x1 = pos.x + trackW - 10.0f;
    const float thumbX = x0 + norm * (x1 - x0);

    if (focused) {
        drawFocusRing(dl, pos, ImVec2(pos.x + trackW, pos.y + h), 8.0f);
    }

    dl->AddRectFilled(ImVec2(x0, cy - 3.5f), ImVec2(x1, cy + 3.5f), toU32(kColControlBg), 3.5f);
    dl->AddRectFilled(ImVec2(x0, cy - 3.5f), ImVec2(thumbX, cy + 3.5f),
                      toU32((hovered || active || focused) ? kColEmeraldHi : kColEmerald), 3.5f);

    if (hovered || active || focused) {
        dl->AddCircleFilled(ImVec2(thumbX, cy), 11.5f, ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, 0.28f)), 20);
    }
    dl->AddCircleFilled(ImVec2(thumbX, cy), 8.0f, IM_COL32(250, 252, 255, 255), 20);
    dl->AddCircle(ImVec2(thumbX, cy), 8.0f, toU32(kColEmerald), 20, 1.5f);

    char valBuf[40];
    std::snprintf(valBuf, sizeof(valBuf), fmt, *val);
    const std::string displayStr = focused ? (std::string("< ") + valBuf + " >") : std::string(valBuf);
    const ImVec2 valSz = ImGui::CalcTextSize(displayStr.c_str());
    dl->AddText(ImVec2(pos.x + width - valSz.x, pos.y + (h - valSz.y) * 0.5f),
                toU32(focused ? kColEmeraldHi : kColTextPrimary), displayStr.c_str());

    ImGui::PopID();
    return changed;
}

bool fluentSliderInt(const char* id, int* val, int vMin, int vMax, const char* fmt, float width = 200.0f) {
    float f = static_cast<float>(*val);
    const int old = *val;
    ImGui::PushID(id);
    const float h = 28.0f;
    const float labelSpace = 84.0f;
    const float trackW = std::max(80.0f, width - labelSpace);
    const ImVec2 pos = ImGui::GetCursorScreenPos();

    ImGui::InvisibleButton("##isl", ImVec2(trackW, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();
    const bool active = ImGui::IsItemActive();

    if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const float mx = ImGui::GetIO().MousePos.x;
        const float norm = std::clamp((mx - (pos.x + 8.0f)) / std::max(1.0f, trackW - 16.0f), 0.0f, 1.0f);
        *val = std::clamp(static_cast<int>(std::lround(vMin + norm * static_cast<float>(vMax - vMin))), vMin, vMax);
        f = static_cast<float>(*val);
    }
    if (focused) {
        const int range = vMax - vMin;
        const int step = (range >= 30) ? 5 : 1;
        const bool dec = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) ||
                         ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true);
        const bool inc = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) ||
                         ImGui::IsKeyPressed(ImGuiKey_RightArrow, true);
        if (dec || inc) {
            *val = std::clamp(*val + (inc ? step : -step), vMin, vMax);
            f = static_cast<float>(*val);
        }
    }

    const float norm = std::clamp((f - static_cast<float>(vMin)) / std::max(1.0f, static_cast<float>(vMax - vMin)), 0.0f, 1.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = pos.y + h * 0.5f;
    const float x0 = pos.x + 10.0f;
    const float x1 = pos.x + trackW - 10.0f;
    const float thumbX = x0 + norm * (x1 - x0);

    if (focused) {
        drawFocusRing(dl, pos, ImVec2(pos.x + trackW, pos.y + h), 8.0f);
    }

    dl->AddRectFilled(ImVec2(x0, cy - 3.5f), ImVec2(x1, cy + 3.5f), toU32(kColControlBg), 3.5f);
    dl->AddRectFilled(ImVec2(x0, cy - 3.5f), ImVec2(thumbX, cy + 3.5f),
                      toU32((hovered || active || focused) ? kColEmeraldHi : kColEmerald), 3.5f);

    if (hovered || active || focused) {
        dl->AddCircleFilled(ImVec2(thumbX, cy), 11.5f, ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, 0.28f)), 20);
    }
    dl->AddCircleFilled(ImVec2(thumbX, cy), 8.0f, IM_COL32(250, 252, 255, 255), 20);
    dl->AddCircle(ImVec2(thumbX, cy), 8.0f, toU32(kColEmerald), 20, 1.5f);

    char valBuf[40];
    std::snprintf(valBuf, sizeof(valBuf), fmt, *val);
    const std::string displayStr = focused ? (std::string("< ") + valBuf + " >") : std::string(valBuf);
    const ImVec2 valSz = ImGui::CalcTextSize(displayStr.c_str());
    dl->AddText(ImVec2(pos.x + width - valSz.x, pos.y + (h - valSz.y) * 0.5f),
                toU32(focused ? kColEmeraldHi : kColTextPrimary), displayStr.c_str());

    ImGui::PopID();
    return (*val != old);
}

void drawHairlineDivider() {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    dl->AddLine(ImVec2(p.x, p.y + 4.0f), ImVec2(p.x + w, p.y + 4.0f), toU32(kColHairline), 1.0f);
    ImGui::Dummy(ImVec2(0.0f, 10.0f));
}

bool fluentPresetTile(const char* id, const char* title, const char* subtitle, bool active,
                      const ImVec2& size, ImFont* fontBold, ImFont* fontSmall) {
    ImGui::PushID(id);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##preset", size);
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(pos.x + size.x, pos.y + size.y);
    const float rounding = 10.0f;

    ImVec4 bg = active ? ImVec4(0.075f, 0.165f, 0.115f, 1.0f)
                       : ((hovered || focused) ? kColCardHover : kColCard);
    ImVec4 bd = active ? ImVec4(0.133f, 0.820f, 0.392f, 0.65f)
                       : (hovered ? kColBorderStrong : kColBorder);

    if (focused) {
        drawFocusRing(dl, pos, p1, rounding);
    }
    dl->AddRectFilled(pos, p1, toU32(bg), rounding);
    if (!focused) {
        dl->AddRect(pos, p1, toU32(bd), rounding, 0, active ? 1.5f : 1.0f);
    }

    if (active) {
        dl->AddCircleFilled(ImVec2(p1.x - 14.0f, pos.y + 14.0f), 4.5f, toU32(kColEmeraldHi), 12);
    }

    if (fontBold) ImGui::PushFont(fontBold);
    const float titleH = ImGui::CalcTextSize(title).y;
    dl->AddText(ImVec2(pos.x + 14.0f, pos.y + 11.0f),
                toU32(active ? kColEmeraldHi : kColTextPrimary), title);
    if (fontBold) ImGui::PopFont();

    if (fontSmall) ImGui::PushFont(fontSmall);
    dl->AddText(ImVec2(pos.x + 14.0f, pos.y + 15.0f + titleH), toU32(kColTextMuted), subtitle);
    if (fontSmall) ImGui::PopFont();

    ImGui::PopID();
    return clicked;
}

template <typename IconFn>
bool fluentNavItem(const char* id, IconFn iconFn, const char* label, bool active,
                   const char* badgeText = nullptr, ImFont* fontLabel = nullptr) {
    ImGui::PushID(id);
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = 42.0f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##nav", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(pos.x + w, pos.y + h);

    if (focused) {
        drawFocusRing(dl, pos, p1, 9.0f);
    }
    if (active) {
        dl->AddRectFilled(pos, p1, toU32(ImVec4(0.086f, 0.639f, 0.290f, 0.14f)), 9.0f);
        if (!focused) {
            dl->AddRect(pos, p1, toU32(ImVec4(0.133f, 0.820f, 0.392f, 0.28f)), 9.0f, 0, 1.0f);
        }
        // Fluent active indicator pill on left edge
        dl->AddRectFilled(ImVec2(pos.x + 3.0f, pos.y + 10.0f),
                          ImVec2(pos.x + 6.5f, pos.y + h - 10.0f),
                          toU32(kColEmeraldHi), 2.0f);
    } else if (hovered || focused) {
        dl->AddRectFilled(pos, p1, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, focused ? 0.09f : 0.05f)), 9.0f);
    }

    const ImU32 iconCol = toU32(active ? kColEmeraldHi : ((hovered || focused) ? kColTextPrimary : kColTextMuted));
    iconFn(dl, ImVec2(pos.x + 24.0f, pos.y + h * 0.5f), 8.5f, iconCol);

    if (fontLabel) ImGui::PushFont(fontLabel);
    const ImVec2 txtSz = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(pos.x + 44.0f, pos.y + (h - txtSz.y) * 0.5f),
                toU32(active ? kColTextPrimary : ((hovered || focused) ? kColTextPrimary : kColTextMuted)),
                label);
    if (fontLabel) ImGui::PopFont();

    if (badgeText && *badgeText) {
        const ImVec2 bSz = ImGui::CalcTextSize(badgeText);
        const float bw = bSz.x + 12.0f;
        const float bh = 20.0f;
        ImVec2 bp0(p1.x - bw - 10.0f, pos.y + (h - bh) * 0.5f);
        dl->AddRectFilled(bp0, ImVec2(bp0.x + bw, bp0.y + bh),
                          toU32(active ? ImVec4(0.086f, 0.639f, 0.290f, 0.30f) : kColControlBg), bh * 0.5f);
        dl->AddText(ImVec2(bp0.x + 6.0f, bp0.y + (bh - bSz.y) * 0.5f),
                    toU32(active ? kColEmeraldHi : kColTextMuted), badgeText);
    }

    ImGui::PopID();
    return clicked;
}

template <typename IconFn>
bool fluentQuickTile(const char* id, IconFn iconFn, const char* label, const char* shortcut,
                     const ImVec2& size, bool highlighted = false, bool danger = false,
                     ImFont* fontSmall = nullptr) {
    ImGui::PushID(id);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##qtile", size);
    const bool hovered = ImGui::IsItemHovered();
    const bool focused = ImGui::IsItemFocused();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p1(pos.x + size.x, pos.y + size.y);

    ImVec4 bg = danger
                    ? ((hovered || focused) ? ImVec4(0.58f, 0.14f, 0.14f, 0.92f) : ImVec4(0.38f, 0.10f, 0.10f, 0.72f))
                    : (highlighted
                           ? ((hovered || focused) ? ImVec4(0.11f, 0.45f, 0.22f, 0.90f) : ImVec4(0.08f, 0.32f, 0.16f, 0.78f))
                           : ((hovered || focused) ? kColCardHover : ImVec4(0.11f, 0.14f, 0.18f, 0.85f)));
    ImVec4 bd = danger ? ImVec4(0.95f, 0.35f, 0.35f, hovered ? 0.60f : 0.30f)
                       : (highlighted ? ImVec4(0.133f, 0.820f, 0.392f, 0.55f)
                                      : (hovered ? kColBorderStrong : kColBorder));

    if (focused) {
        drawFocusRing(dl, pos, p1, 10.0f);
    }
    dl->AddRectFilled(pos, p1, toU32(bg), 10.0f);
    if (!focused) {
        dl->AddRect(pos, p1, toU32(bd), 10.0f, 0, 1.0f);
    }

    const ImU32 iconCol = danger ? toU32(ImVec4(1.0f, 0.75f, 0.75f, 1.0f))
                                 : (highlighted ? toU32(kColEmeraldHi) : toU32(kColTextPrimary));
    iconFn(dl, ImVec2(pos.x + size.x * 0.5f, pos.y + size.y * 0.28f), 9.0f, iconCol);

    const ImVec2 lblSz = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(pos.x + (size.x - lblSz.x) * 0.5f, pos.y + size.y * 0.48f),
                toU32(kColTextPrimary), label);

    if (shortcut && *shortcut) {
        if (fontSmall) ImGui::PushFont(fontSmall);
        const ImVec2 scSz = ImGui::CalcTextSize(shortcut);
        dl->AddText(ImVec2(pos.x + (size.x - scSz.x) * 0.5f, pos.y + size.y * 0.72f),
                    toU32(kColTextSubtle), shortcut);
        if (fontSmall) ImGui::PopFont();
    }

    ImGui::PopID();
    return clicked;
}

const char* resolutionShortName(ResolutionTier r) {
    switch (r) {
        case ResolutionTier::Res720p:    return "720p";
        case ResolutionTier::Res1080p:   return "1080p";
        case ResolutionTier::Res1080pHQ: return "1080p HQ";
        case ResolutionTier::Res1440p:   return "1440p";
    }
    return "1080p";
}

const char* upscalerShortName(UpscalerMode u) {
    switch (u) {
        case UpscalerMode::Bilinear:     return "Bilinear";
        case UpscalerMode::Lanczos3:     return "Lanczos3";
        case UpscalerMode::FidelityFXCAS:return "FidelityFX CAS";
        case UpscalerMode::NvidiaRtxVSR: return "RTX VSR";
    }
    return "CAS";
}

} // namespace

// ============================================================================
// UiManager Lifecycle & Asset Loading
// ============================================================================
UiManager::UiManager() = default;

UiManager::~UiManager() {
    shutdown();
}

void UiManager::loadFonts() {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();

#ifdef __ANDROID__
    const char* regCandidates[] = {
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/Roboto-Regular.ttf",
        "/system/fonts/RobotoFlex-Regular.ttf",
        "/system/fonts/NotoSans-Regular.ttf",
        "/system/fonts/DroidSans.ttf",
    };
    const char* semiCandidates[] = {
        "/system/fonts/RobotoStatic-Medium.ttf",
        "/system/fonts/Roboto-Medium.ttf",
        "/system/fonts/RobotoStatic-Bold.ttf",
        "/system/fonts/Roboto-Bold.ttf",
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/Roboto-Regular.ttf",
    };
    const char* boldCandidates[] = {
        "/system/fonts/RobotoStatic-Bold.ttf",
        "/system/fonts/Roboto-Bold.ttf",
        "/system/fonts/RobotoStatic-Medium.ttf",
        "/system/fonts/Roboto-Medium.ttf",
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/Roboto-Regular.ttf",
    };
    const char* monoCandidates[] = {
        "/system/fonts/DroidSansMono.ttf",
        "/system/fonts/RobotoMono-Regular.ttf",
        "/system/fonts/CutiveMono.ttf",
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/Roboto-Regular.ttf",
    };
#elif defined(_WIN32)
    const char* regCandidates[]  = { "C:\\Windows\\Fonts\\segoeui.ttf" };
    const char* semiCandidates[] = { "C:\\Windows\\Fonts\\seguisb.ttf" };
    const char* boldCandidates[] = { "C:\\Windows\\Fonts\\segoeuib.ttf" };
    const char* monoCandidates[] = { "C:\\Windows\\Fonts\\CascadiaMono.ttf", "C:\\Windows\\Fonts\\consola.ttf" };
#elif defined(__APPLE__)
    const char* regCandidates[] = {
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
    };
    const char* semiCandidates[] = {
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
    };
    const char* boldCandidates[] = {
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
    };
    const char* monoCandidates[] = {
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
        "/System/Library/Fonts/Supplemental/Courier New.ttf",
    };
#else
    const char* regCandidates[] = {
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/google-noto-vf/NotoSans[wght].ttf",
        "/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/run/host/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
        "/run/host/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/run/host/usr/share/fonts/noto/NotoSans-Regular.ttf",
    };
    const char* semiCandidates[] = {
        "/usr/share/fonts/noto/NotoSans-SemiBold.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/google-noto/NotoSans-SemiBold.ttf",
        "/usr/share/fonts/google-noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
        "/run/host/usr/share/fonts/google-noto/NotoSans-Bold.ttf",
        "/run/host/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
    };
    const char* boldCandidates[] = {
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/google-noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
        "/run/host/usr/share/fonts/google-noto/NotoSans-Bold.ttf",
        "/run/host/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
    };
    const char* monoCandidates[] = {
        "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/google-noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/adwaita-mono-fonts/AdwaitaMono-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",
        "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/liberation-mono/LiberationMono-Regular.ttf",
        "/run/host/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",
    };
#endif

    auto findFirst = [](const auto& list) -> const char* {
        for (const char* p : list) {
            std::error_code ec;
            if (std::filesystem::exists(p, ec)) return p;
        }
        return nullptr;
    };

    const char* regPath  = findFirst(regCandidates);
    const char* semiPath = findFirst(semiCandidates);
    const char* boldPath = findFirst(boldCandidates);
    const char* monoPath = findFirst(monoCandidates);

#ifdef __ANDROID__
    // Rasterize Roboto at 2.5x native OLED density so fonts remain razor-sharp across
    // both phone cover screens (~2.4x) and unfolded 8" foldable displays (~2.2x-2.6x).
    const float s = 2.5f;
    io.Fonts->TexDesiredWidth = 2048;
    const float szBody = 16.5f;
    const float szSmall = 14.0f;
    const float szHeading = 21.5f;
    const float szTitle = 26.5f;
    const float szMono = 14.5f;
#else
    const float s = std::clamp(uiScale_, 1.0f, 1.6f);
    const float szBody = 16.5f;
    const float szSmall = 14.0f;
    const float szHeading = 21.5f;
    const float szTitle = 27.0f;
    const float szMono = 14.5f;
#endif

    bool loadedTtf = false;
    if (regPath) {
        fontBody_  = io.Fonts->AddFontFromFileTTF(regPath, szBody * s);
        fontSmall_ = io.Fonts->AddFontFromFileTTF(regPath, szSmall * s);
        loadedTtf = (fontBody_ != nullptr && fontSmall_ != nullptr);
    }

    if (!loadedTtf) {
        io.Fonts->Clear();
        fontBody_  = io.Fonts->AddFontDefault();
        fontSmall_ = fontBody_;
        fontSemibold_ = fontBody_;
        fontHeading_  = fontBody_;
        fontTitle_    = fontBody_;
        fontMono_     = fontBody_;
        io.FontGlobalScale = 1.0f;
        io.FontDefault = fontBody_;
        LOG_WARN("UI", "System TTF font unavailable; using crisp ImGui default font.");
        return;
    }

#ifdef __ANDROID__
    io.FontGlobalScale = 1.0f / s;
    LOG_INFO("UI", std::string("Loaded Android TTF font: ") + regPath +
                       " (rasterScale=" + std::to_string(s) + ")");
#endif

    if (semiPath) {
        fontSemibold_ = io.Fonts->AddFontFromFileTTF(semiPath, szBody * s);
        fontHeading_  = io.Fonts->AddFontFromFileTTF(semiPath, szHeading * s);
    }
    if (!fontSemibold_) fontSemibold_ = fontBody_;
    if (!fontHeading_)  fontHeading_  = fontBody_;

    if (boldPath) {
        fontTitle_ = io.Fonts->AddFontFromFileTTF(boldPath, szTitle * s);
    }
    if (!fontTitle_) fontTitle_ = fontHeading_;

    if (monoPath) {
        fontMono_ = io.Fonts->AddFontFromFileTTF(monoPath, szMono * s);
    }
    if (!fontMono_) fontMono_ = fontSmall_;

    io.FontDefault = fontBody_;
}

void* UiManager::logoImGuiTextureId() const {
#ifdef _WIN32
    return logoSrv_ ? reinterpret_cast<void*>(logoSrv_.Get()) : nullptr;
#else
    return glLogoTex_ != 0 ? reinterpret_cast<void*>(static_cast<uintptr_t>(glLogoTex_)) : nullptr;
#endif
}

#ifdef _WIN32
void UiManager::loadEmbeddedLogoTexture(ID3D11Device* device) {
    logoSrv_.Reset();
    logoW_ = logoH_ = 0;
    if (!device) return;

    HMODULE hMod = GetModuleHandleW(nullptr);
    HRSRC hRes = FindResourceW(hMod, MAKEINTRESOURCEW(IDR_APP_LOGO_PNG), RT_RCDATA);
    if (!hRes) return;
    HGLOBAL hMem = LoadResource(hMod, hRes);
    if (!hMem) return;
    const DWORD resSize = SizeofResource(hMod, hRes);
    void* resData = LockResource(hMem);
    if (!resData || resSize == 0) return;

    ComPtr<IWICImagingFactory> wicFactory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&wicFactory))) || !wicFactory) {
        return;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(wicFactory->CreateStream(&stream)) || !stream) return;
    if (FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(resData), resSize))) return;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wicFactory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        !decoder) {
        return;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) return;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wicFactory->CreateFormatConverter(&converter)) || !converter) return;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return;
    }

    UINT w = 0, h = 0;
    if (FAILED(converter->GetSize(&w, &h)) || w == 0 || h == 0) return;

    const UINT stride = w * 4;
    std::vector<uint8_t> pixels(static_cast<size_t>(stride) * h);
    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) {
        return;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = pixels.data();
    initData.SysMemPitch = stride;

    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, &initData, &tex)) || !tex) return;
    if (SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &logoSrv_)) && logoSrv_) {
        logoW_ = w;
        logoH_ = h;
    }
}

bool UiManager::init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context) {
    if (initialized_) return true;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = nullptr;

    loadFonts();
    applyFluentDarkTheme();
    loadEmbeddedLogoTexture(device);

    if (!ImGui_ImplWin32_Init(hwnd)) {
        LOG_ERROR("UI", "ImGui_ImplWin32_Init failed.");
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplDX11_Init(device, context)) {
        LOG_ERROR("UI", "ImGui_ImplDX11_Init failed.");
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    lastRenderTimeSec_ = monotonicNowSec();
    initialized_ = true;
    LOG_INFO("UI", "Fluent Dark UI Manager initialized (D3D11 + Gamepad Nav).");
    return true;
}

bool UiManager::handleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!initialized_) return false;
    return ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam) != 0;
}
#elif defined(__ANDROID__)
namespace {
float computeAndroidLogicalScale(uint32_t widthPx, uint32_t heightPx, float density, float userMult) {
    // Match native Android dp scale (~0.96x of displayMetrics.density) so phones get ~420dp
    // logical width and 8" foldables get ~820-920dp spacious tablet proportions, scaled by
    // the user's optional UI Scale preference (70%-140%).
    const float clampedDens = std::clamp(density, 1.0f, 4.5f);
    const float shortPx = static_cast<float>(std::min(std::max(widthPx, 320u), std::max(heightPx, 240u)));
    const float baseScale = std::clamp(clampedDens * 0.96f, 1.5f, 3.0f);
    const float desired = baseScale * std::clamp(userMult, 0.70f, 1.40f);
    const float maxScaleForShort = std::max(1.5f, shortPx / 340.0f);
    return std::clamp(desired, 1.25f, std::min(3.80f, maxScaleForShort));
}
} // namespace

bool UiManager::initAndroid(uint32_t width, uint32_t height, float density) {
    if (initialized_) return true;

    androidViewportW_ = std::max(width, 320u);
    androidViewportH_ = std::max(height, 240u);
    androidDensity_ = std::clamp(density, 1.0f, 4.5f);
    androidLogicalScale_ = computeAndroidLogicalScale(androidViewportW_, androidViewportH_, androidDensity_, androidUserScale_);

    handheldMode_ = true;
    uiScale_ = 1.0f; // DisplayFramebufferScale handles full DPI scaling uniformly
    focusContentNextFrame_ = true;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(
        static_cast<float>(androidViewportW_) / androidLogicalScale_,
        static_cast<float>(androidViewportH_) / androidLogicalScale_);
    io.DisplayFramebufferScale = ImVec2(androidLogicalScale_, androidLogicalScale_);
    ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        if (text) androidSetClipboardText(text);
    };

    loadFonts();
    applyFluentDarkTheme();

    if (!ImGui_ImplOpenGL3_Init("#version 300 es")) {
        LOG_ERROR("UI", "ImGui_ImplOpenGL3_Init(#version 300 es) failed on Android.");
        ImGui::DestroyContext();
        return false;
    }

    lastRenderTimeSec_ = monotonicNowSec();
    initialized_ = true;
    LOG_INFO("UI", "Fluent Dark UI Manager initialized (Android GLES3 HiDPI phys=" +
                       std::to_string(androidViewportW_) + "x" + std::to_string(androidViewportH_) +
                       ", density=" + std::to_string(androidDensity_) +
                       ", scale=" + std::to_string(androidLogicalScale_) + ", logical=" +
                       std::to_string(static_cast<int>(io.DisplaySize.x)) + "x" +
                       std::to_string(static_cast<int>(io.DisplaySize.y)) + ").");
    return true;
}

void UiManager::setAndroidViewport(uint32_t width, uint32_t height, float density) {
    androidViewportW_ = std::max(width, 1u);
    androidViewportH_ = std::max(height, 1u);
    if (density > 0.5f) {
        androidDensity_ = std::clamp(density, 1.0f, 4.5f);
    }
    androidLogicalScale_ = computeAndroidLogicalScale(androidViewportW_, androidViewportH_, androidDensity_, androidUserScale_);
    if (initialized_) {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(
            static_cast<float>(androidViewportW_) / androidLogicalScale_,
            static_cast<float>(androidViewportH_) / androidLogicalScale_);
        io.DisplayFramebufferScale = ImVec2(androidLogicalScale_, androidLogicalScale_);
    }
}

void UiManager::feedAndroidTouch(float x, float y, bool down) {
    if (!initialized_) return;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(x / androidLogicalScale_, y / androidLogicalScale_);
    io.AddMouseButtonEvent(0, down);
}

void UiManager::setAndroidTouchPointers(const std::vector<TouchPointer>& physicalPointers) {
    activeTouchPointers_.clear();
    const float inv = (androidLogicalScale_ > 0.1f) ? (1.0f / androidLogicalScale_) : 1.0f;
    activeTouchPointers_.reserve(physicalPointers.size());
    for (const auto& p : physicalPointers) {
        activeTouchPointers_.push_back(TouchPointer{ p.id, p.x * inv, p.y * inv });
    }
}

void UiManager::feedAndroidGamepadNav(const GamepadState& gp) {
    if (!initialized_) return;
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_GamepadFaceDown, gp.a);
    io.AddKeyEvent(ImGuiKey_GamepadFaceRight, gp.b);
    io.AddKeyEvent(ImGuiKey_GamepadFaceLeft, gp.x);
    io.AddKeyEvent(ImGuiKey_GamepadFaceUp, gp.y);
    io.AddKeyEvent(ImGuiKey_GamepadDpadUp, gp.dpadUp);
    io.AddKeyEvent(ImGuiKey_GamepadDpadDown, gp.dpadDown);
    io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, gp.dpadLeft);
    io.AddKeyEvent(ImGuiKey_GamepadDpadRight, gp.dpadRight);
    io.AddKeyEvent(ImGuiKey_GamepadL1, gp.leftShoulder);
    io.AddKeyEvent(ImGuiKey_GamepadR1, gp.rightShoulder);
    io.AddKeyEvent(ImGuiKey_GamepadBack, gp.view);
    io.AddKeyEvent(ImGuiKey_GamepadStart, gp.menu);
    io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft,  gp.leftThumbX < -0.25f, std::clamp(-gp.leftThumbX, 0.0f, 1.0f));
    io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, gp.leftThumbX >  0.25f, std::clamp( gp.leftThumbX, 0.0f, 1.0f));
    io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp,    gp.leftThumbY >  0.25f, std::clamp( gp.leftThumbY, 0.0f, 1.0f));
    io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown,  gp.leftThumbY < -0.25f, std::clamp(-gp.leftThumbY, 0.0f, 1.0f));
}
#else
bool UiManager::initLinux(SDL_Window* window, void* glContext) {
    if (initialized_) return true;

    handheldMode_ = detectSteamDeckHandheld();
    uiScale_ = 1.0f;
    if (handheldMode_) {
        int drawW = 1280;
        int drawH = 800;
        if (window) {
            SDL_GL_GetDrawableSize(window, &drawW, &drawH);
        }
        // Crisp handheld legibility on Steam Deck 7-inch LCD/OLED (1280x800) & DeckHD Native (1920x1200)
        uiScale_ = (drawW >= 1600) ? 1.38f : 1.18f;
        focusContentNextFrame_ = true;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = nullptr;

    loadFonts();
    applyFluentDarkTheme();

    if (!ImGui_ImplSDL2_InitForOpenGL(window, glContext)) {
        LOG_ERROR("UI", "ImGui_ImplSDL2_InitForOpenGL failed.");
        ImGui::DestroyContext();
        return false;
    }
    ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_AutoAll);
    if (!ImGui_ImplOpenGL3_Init("#version 330 core")) {
        LOG_ERROR("UI", "ImGui_ImplOpenGL3_Init failed.");
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    lastRenderTimeSec_ = monotonicNowSec();
    initialized_ = true;
    LOG_INFO("UI", std::string("Fluent Dark UI Manager initialized (OpenGL3/SDL2 + Gamepad Nav") +
                       (handheldMode_ ? ", SteamOS Handheld UI scale=" + std::to_string(uiScale_) : "") + ").");
    return true;
}

bool UiManager::handleSdlEvent(const SDL_Event* event) {
    if (!initialized_ || !event) return false;
    return ImGui_ImplSDL2_ProcessEvent(event);
}

void UiManager::setLinuxLogoTexture(uint32_t glTexId, uint32_t w, uint32_t h) {
    glLogoTex_ = glTexId;
    logoW_ = w;
    logoH_ = h;
}
#endif

void UiManager::shutdown() {
    if (!initialized_) return;
#ifdef _WIN32
    logoSrv_.Reset();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
#elif defined(__ANDROID__)
    glLogoTex_ = 0;
    ImGui_ImplOpenGL3_Shutdown();
#else
    glLogoTex_ = 0;
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
#endif
    ImGui::DestroyContext();
    initialized_ = false;
}

bool UiManager::wantsKeyboard() const {
    if (!initialized_) return false;
    return ImGui::GetIO().WantCaptureKeyboard;
}

bool UiManager::wantsMouse() const {
    if (!initialized_) return false;
    return ImGui::GetIO().WantCaptureMouse;
}

bool UiManager::isAnimating() const {
    return (drawerAnim_ > 0.005f && drawerAnim_ < 0.995f);
}

void UiManager::applyFluentDarkTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();

    style.WindowRounding    = 12.0f;
    style.ChildRounding     = 12.0f;
    style.FrameRounding     = 8.0f;
    style.PopupRounding     = 10.0f;
    style.ScrollbarRounding = 8.0f;
    style.GrabRounding      = 8.0f;
    style.TabRounding       = 8.0f;

    style.WindowPadding     = ImVec2(18.0f * uiScale_, 16.0f * uiScale_);
    style.FramePadding      = ImVec2(12.0f * uiScale_, 8.0f * uiScale_);
    style.ItemSpacing       = ImVec2(12.0f * uiScale_, 10.0f * uiScale_);
    style.ItemInnerSpacing  = ImVec2(8.0f * uiScale_, 6.0f * uiScale_);
    style.ScrollbarSize     = 11.0f * uiScale_;
    style.WindowBorderSize  = 1.0f;
    style.ChildBorderSize   = 1.0f;
    style.FrameBorderSize   = 1.0f;

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text]                  = kColTextPrimary;
    c[ImGuiCol_TextDisabled]          = kColTextMuted;
    c[ImGuiCol_WindowBg]              = kColCanvas;
    c[ImGuiCol_ChildBg]               = kColCard;
    c[ImGuiCol_PopupBg]               = ImVec4(0.082f, 0.102f, 0.133f, 0.98f);
    c[ImGuiCol_Border]                = kColBorder;
    c[ImGuiCol_BorderShadow]          = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]               = kColSurface;
    c[ImGuiCol_FrameBgHovered]        = kColControlBg;
    c[ImGuiCol_FrameBgActive]         = kColControlHover;
    c[ImGuiCol_TitleBg]               = kColSidebar;
    c[ImGuiCol_TitleBgActive]         = kColSidebar;
    c[ImGuiCol_CheckMark]             = kColEmeraldHi;
    c[ImGuiCol_SliderGrab]            = kColEmerald;
    c[ImGuiCol_SliderGrabActive]      = kColEmeraldHi;
    c[ImGuiCol_Button]                = kColControlBg;
    c[ImGuiCol_ButtonHovered]         = kColControlHover;
    c[ImGuiCol_ButtonActive]          = kColEmerald;
    c[ImGuiCol_Header]                = ImVec4(0.11f, 0.14f, 0.18f, 1.00f);
    c[ImGuiCol_HeaderHovered]         = ImVec4(0.086f, 0.639f, 0.290f, 0.35f);
    c[ImGuiCol_HeaderActive]          = kColEmerald;
    c[ImGuiCol_Separator]             = kColHairline;
    c[ImGuiCol_ScrollbarBg]           = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ScrollbarGrab]         = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
    c[ImGuiCol_ScrollbarGrabHovered]  = ImVec4(1.0f, 1.0f, 1.0f, 0.26f);
    c[ImGuiCol_ScrollbarGrabActive]   = kColEmerald;
    c[ImGuiCol_NavCursor]             = kColEmeraldHi;
}

void UiManager::samplePerfHistory(const StreamStats& stats) {
    const double now = monotonicNowSec();
    if (now - lastHistorySampleSec_ >= 0.20) {
        lastHistorySampleSec_ = now;
        fpsHistory_[historyHead_] = static_cast<float>(std::clamp(stats.fps, 0.0, 120.0));
        bitrateHistory_[historyHead_] = static_cast<float>(std::clamp(stats.bitrateMbps, 0.0, 60.0));
        historyHead_ = (historyHead_ + 1) % kSparklineSamples;
        if (historyCount_ < kSparklineSamples) {
            ++historyCount_;
        }
    }
}

// ============================================================================
// Top-Level Frame Entry
// ============================================================================
void UiManager::render(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks) {
    if (!initialized_) return;

    const double nowSec = monotonicNowSec();
    const float dt = static_cast<float>(std::clamp(nowSec - lastRenderTimeSec_, 0.001, 0.05));
    lastRenderTimeSec_ = nowSec;

    const bool isStreaming = (viewState.sessionState == SessionState::Streaming);
    const float drawerTarget = (isStreaming && viewState.showInStreamDrawer) ? 1.0f : 0.0f;
    drawerAnim_ += (drawerTarget - drawerAnim_) * std::min(1.0f, dt * 16.0f);
    if (std::fabs(drawerTarget - drawerAnim_) < 0.004f) {
        drawerAnim_ = drawerTarget;
    }

    if (isStreaming) {
        samplePerfHistory(viewState.stats);
    }

    const bool drawerOpenNow = (isStreaming && viewState.showInStreamDrawer);
    if (drawerOpenNow && !wasDrawerOpen_) {
        focusDrawerNextFrame_ = true;
        if (handheldMode_) {
            activeDrawerTab_ = 0; // Open directly on Quick Actions tab on handheld
        }
    }
    wasDrawerOpen_ = drawerOpenNow;

    // Enable ImGui gamepad navigation in menus/drawer, disable during active gameplay
    ImGuiIO& io = ImGui::GetIO();
    if (!isStreaming || viewState.showInStreamDrawer) {
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    } else {
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    }

#ifdef _WIN32
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
#elif defined(__ANDROID__)
    androidUserScale_ = std::clamp(config.uiScaleMultiplier, 0.70f, 1.40f);
    androidLogicalScale_ = computeAndroidLogicalScale(androidViewportW_, androidViewportH_, androidDensity_, androidUserScale_);
    io.DisplaySize = ImVec2(
        static_cast<float>(androidViewportW_) / androidLogicalScale_,
        static_cast<float>(androidViewportH_) / androidLogicalScale_);
    io.DisplayFramebufferScale = ImVec2(androidLogicalScale_, androidLogicalScale_);
    io.DeltaTime = dt;
    ImGui_ImplOpenGL3_NewFrame();
#else
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL2_NewFrame();
#endif
    ImGui::NewFrame();

    if (!isStreaming) {
        viewState.virtualGamepadActive = false;
        viewState.virtualGamepadState = GamepadState{};
#ifdef __ANDROID__
        leftStickPointerId_ = -1;
        rightStickPointerId_ = -1;
        prevVirtualButtonMask_ = 0;
#endif
        renderLauncher(config, viewState, callbacks);
    } else {
#ifdef __ANDROID__
        renderAndroidInStreamOverlays(config, viewState, callbacks);
#endif
        if (config.showPerfHud) {
            renderPerfHud(config, viewState);
        }
        if (drawerAnim_ > 0.005f) {
            renderInStreamDrawer(config, viewState, callbacks);
        }
        if (viewState.showLogWindow) {
            renderLogsView(viewState, false);
        }
    }

    renderToast(viewState);

    ImGui::Render();
#ifdef _WIN32
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
#else
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
#endif
}

// ============================================================================
// Controller Shortcuts, Handheld Top Bar & Persistent Button Hint Footer
// ============================================================================
void UiManager::handleLauncherGamepadShortcuts(AppConfig& /*config*/, UiViewState& viewState, const UiCallbacks& callbacks) {
    if (!viewState.auth.signedIn) return;
    if (ImGui::IsAnyItemActive()) return;

    // L1 / R1: Switch primary tabs (Consoles <-> Settings <-> Logs)
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) {
        activeNav_ = (activeNav_ + 2) % 3;
        focusContentNextFrame_ = true;
    } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) {
        activeNav_ = (activeNav_ + 1) % 3;
        focusContentNextFrame_ = true;
    }

    // L2 / R2: Switch sub-tabs (Settings categories or Log level filter)
    if (activeNav_ == 1) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL2, false)) {
            activeSettingsTab_ = (activeSettingsTab_ + 3) % 4;
            focusContentNextFrame_ = true;
        } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR2, false)) {
            activeSettingsTab_ = (activeSettingsTab_ + 1) % 4;
            focusContentNextFrame_ = true;
        }
    } else if (activeNav_ == 2) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL2, false)) {
            logFilterLevel_ = (logFilterLevel_ + 3) % 4;
        } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR2, false)) {
            logFilterLevel_ = (logFilterLevel_ + 1) % 4;
        }
    }

    // X button: Context quick action (Auto-Tune on Consoles, Clear on Logs)
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false)) {
        if (activeNav_ == 0 && !viewState.autoTuneRunning && callbacks.onRunAutoTune) {
            callbacks.onRunAutoTune(true);
        } else if (activeNav_ == 2) {
            Logger::instance().clear();
        }
    }

    // Y button: Context secondary action (Refresh Consoles on Consoles, Run Auto-Tune on Settings)
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) {
        if (activeNav_ == 0 && !viewState.loadingConsoles && callbacks.onRefreshConsoles) {
            callbacks.onRefreshConsoles();
        } else if (activeNav_ == 1 && !viewState.autoTuneRunning && callbacks.onRunAutoTune) {
            callbacks.onRunAutoTune(false);
        }
    }

    // B button: Cancel connecting / Dismiss Auto-Tune / Return to Consoles
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
        const bool isConnectingOrErr =
            viewState.sessionState == SessionState::Authenticating ||
            viewState.sessionState == SessionState::Provisioning ||
            viewState.sessionState == SessionState::WaitingForConsoleAuth ||
            viewState.sessionState == SessionState::NegotiatingWebRTC ||
            viewState.sessionState == SessionState::ConnectingICE ||
            viewState.sessionState == SessionState::Error;
        if (isConnectingOrErr) {
            viewState.sessionState = SessionState::Disconnected;
            viewState.sessionStatusText.clear();
            if (callbacks.onDisconnect) callbacks.onDisconnect();
        } else if (viewState.showAutoTuneCard) {
            viewState.showAutoTuneCard = false;
        } else if (activeNav_ != 0) {
            activeNav_ = 0;
            focusContentNextFrame_ = true;
        }
    }
}

void UiManager::renderHandheldTopBar(UiViewState& viewState, const UiCallbacks& callbacks) {
    const float availRootW = ImGui::GetContentRegionAvail().x;
    const bool narrowHeader = (availRootW < 760.0f);
#ifdef __ANDROID__
    const float safeTopPad = 22.0f;
#else
    const float safeTopPad = 0.0f;
#endif
    const float barH = (narrowHeader ? 104.0f : 60.0f) * uiScale_ + safeTopPad;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSidebar);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2((narrowHeader ? 14.0f : 18.0f) * uiScale_, 10.0f * uiScale_));
    ImGui::BeginChild("##HandheldTopBar", ImVec2(0.0f, barH),
                      ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        if (safeTopPad > 0.0f) {
            ImGui::Dummy(ImVec2(0.0f, safeTopPad));
        }

        const float winW = ImGui::GetWindowWidth();
        const float padX = (narrowHeader ? 14.0f : 18.0f) * uiScale_;

        char consolesLbl[32];
        if (!viewState.consoles.empty()) {
            std::snprintf(consolesLbl, sizeof(consolesLbl), "Consoles (%zu)", viewState.consoles.size());
        } else {
            std::snprintf(consolesLbl, sizeof(consolesLbl), "Consoles");
        }
        const char* navLabels[] = { consolesLbl, "Settings", "Logs" };

        if (narrowHeader) {
            // Compact 2-row header for phones & narrow cover screens (fits down to 320px logical width)
            const float row1Y = ImGui::GetCursorPosY();
            const float logoSz = 28.0f * uiScale_;
            const ImVec2 p = ImGui::GetCursorScreenPos();
            if (void* texId = logoImGuiTextureId()) {
                ImGui::Image(reinterpret_cast<ImTextureID>(texId), ImVec2(logoSz, logoSz));
            } else {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(p, ImVec2(p.x + logoSz, p.y + logoSz), toU32(kColEmeraldDeep), 7.0f);
                drawIconGuide(dl, ImVec2(p.x + logoSz * 0.5f, p.y + logoSz * 0.5f), 8.5f * uiScale_, IM_COL32(255, 255, 255, 255));
                ImGui::Dummy(ImVec2(logoSz, logoSz));
            }
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::SetCursorPosY(row1Y + 3.0f);
            ImGui::PushFont(fontSemibold_);
            ImGui::TextColored(kColTextPrimary, "XcitedStream");
            ImGui::PopFont();

            const float signOutW = 84.0f * uiScale_;
            ImGui::SameLine(std::max(165.0f, winW - padX - signOutW));
            ImGui::SetCursorPosY(row1Y);
            ImGui::PushFont(fontSmall_);
            if (fluentSecondaryButton("Sign Out", ImVec2(signOutW, 30.0f * uiScale_), false)) {
                if (callbacks.onSignOut) callbacks.onSignOut();
            }
            ImGui::PopFont();

            ImGui::SetCursorPosY(row1Y + 38.0f * uiScale_);
            ImGui::PushFont(fontSemibold_);
            if (fluentSegmentedControl("##handheld_nav", &activeNav_, navLabels, 3,
                                       ImGui::GetContentRegionAvail().x, 38.0f * uiScale_, true)) {
                focusContentNextFrame_ = true;
            }
            ImGui::PopFont();
        } else {
            const float rowMidY = safeTopPad + 30.0f * uiScale_;
            const float contentH = 40.0f * uiScale_;

            // Left: Compact Brand Emblem + Name
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float logoSz = 34.0f * uiScale_;
            if (void* texId = logoImGuiTextureId()) {
                ImGui::Image(reinterpret_cast<ImTextureID>(texId), ImVec2(logoSz, logoSz));
            } else {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(p, ImVec2(p.x + logoSz, p.y + logoSz), toU32(kColEmeraldDeep), 8.0f);
                drawIconGuide(dl, ImVec2(p.x + logoSz * 0.5f, p.y + logoSz * 0.5f), 10.0f * uiScale_, IM_COL32(255, 255, 255, 255));
                ImGui::Dummy(ImVec2(logoSz, logoSz));
            }
            ImGui::SameLine(0.0f, 10.0f);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4.0f * uiScale_);
            ImGui::PushFont(fontSemibold_);
            ImGui::TextColored(kColTextPrimary, "XcitedStream");
            ImGui::PopFont();

            // Center: [L1]  Consoles | Settings | Logs  [R1]
            const bool showBumpers = (winW >= 860.0f);
            const float bumperW = showBumpers ? (46.0f * uiScale_) : 0.0f;
            const float maxSegAvail = std::max(240.0f, winW - (showBumpers ? 440.0f : 330.0f) * uiScale_);
            const float segW = std::clamp(winW * 0.40f, 240.0f * uiScale_, std::min(500.0f * uiScale_, maxSegAvail));
            const float groupW = segW + (showBumpers ? (bumperW * 2.0f + 16.0f) : 0.0f);
            const float centerStartX = std::max(185.0f * uiScale_, (winW - groupW) * 0.5f);

            if (showBumpers) {
                ImGui::SameLine(centerStartX);
                ImGui::SetCursorPosY(rowMidY - 14.0f * uiScale_);
                drawBumperChip("L1", fontSmall_);
                ImGui::SameLine(0.0f, 8.0f);
            } else {
                ImGui::SameLine(centerStartX);
            }
            ImGui::SetCursorPosY(rowMidY - contentH * 0.5f);
            ImGui::PushFont(fontSemibold_);
            if (fluentSegmentedControl("##handheld_nav", &activeNav_, navLabels, 3, segW, contentH, true)) {
                focusContentNextFrame_ = true;
            }
            ImGui::PopFont();

            if (showBumpers) {
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::SetCursorPosY(rowMidY - 14.0f * uiScale_);
                drawBumperChip("R1", fontSmall_);
            }

            // Right: Gamertag + Sign Out
            const float signOutW = 92.0f * uiScale_;
            const std::string gt = viewState.auth.gamertag;
            ImGui::PushFont(fontSmall_);
            const float gtW = ImGui::CalcTextSize(gt.c_str()).x;
            ImGui::PopFont();

            const float rightX = winW - padX - signOutW - (gt.empty() ? 0.0f : (gtW + 14.0f));
            if (rightX > centerStartX + groupW + 12.0f && !gt.empty()) {
                ImGui::SameLine(rightX);
                ImGui::SetCursorPosY(rowMidY - 10.0f * uiScale_);
                ImGui::PushFont(fontSmall_);
                ImGui::TextColored(kColEmeraldHi, "%s", gt.c_str());
                ImGui::PopFont();
                ImGui::SameLine(0.0f, 12.0f);
            } else {
                ImGui::SameLine(winW - padX - signOutW);
            }
            ImGui::SetCursorPosY(rowMidY - 17.0f * uiScale_);
            ImGui::PushFont(fontSmall_);
            if (fluentSecondaryButton("Sign Out", ImVec2(signOutW, 34.0f * uiScale_), false)) {
                if (callbacks.onSignOut) callbacks.onSignOut();
            }
            ImGui::PopFont();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

void UiManager::renderControllerHintBar(const UiViewState& viewState) {
    const float barH = 42.0f * uiScale_;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSidebar);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * uiScale_, 8.0f * uiScale_));
    ImGui::BeginChild("##ControllerHintBar", ImVec2(0.0f, barH),
                      ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav);
    {
        const ImVec4 colA(0.086f, 0.58f, 0.27f, 1.0f);
        const ImVec4 colB(0.75f, 0.21f, 0.22f, 1.0f);
        const ImVec4 colX(0.16f, 0.44f, 0.78f, 1.0f);
        const ImVec4 colY(0.76f, 0.54f, 0.12f, 1.0f);
        const ImVec4 colNeutral(0.18f, 0.22f, 0.29f, 1.0f);

        auto sep = [&]() { ImGui::SameLine(0.0f, 18.0f * uiScale_); };

        if (!viewState.auth.signedIn) {
            drawControllerHintItem("A", "Select / Sign In", colA, kColTextPrimary, fontSmall_);
            sep();
            ImGui::PushFont(fontSmall_);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
            ImGui::TextColored(kColTextMuted, "Tip: Scan the QR code with your phone for instant login");
            ImGui::PopFont();
        } else if (activeNav_ == 0) {
            drawControllerHintItem("A", "Stream / Select", colA, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("L1 / R1", "Switch Tabs", colNeutral, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("X", "Auto-Tune", colX, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("Y", "Refresh", colY, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("B", "Back / Cancel", colB, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("R-Stick", "Scroll", colNeutral, kColTextPrimary, fontSmall_);
        } else if (activeNav_ == 1) {
            drawControllerHintItem("A", "Toggle", colA, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("D-Pad </>", "Adjust Slider", colNeutral, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("L1 / R1", "Main Tabs", colNeutral, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("L2 / R2", "Settings Tab", colNeutral, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("Y", "Auto-Tune", colY, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("B", "Consoles", colB, kColTextPrimary, fontSmall_);
        } else {
            drawControllerHintItem("L1 / R1", "Main Tabs", colNeutral, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("L2 / R2", "Filter Level", colNeutral, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("X", "Clear Logs", colX, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("R-Stick", "Scroll", colNeutral, kColTextPrimary, fontSmall_);
            sep();
            drawControllerHintItem("B", "Consoles", colB, kColTextPrimary, fontSmall_);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

// ============================================================================
// Launcher Shell (Handheld Top Bar OR Desktop Left Fluent Sidebar + Canvas)
// ============================================================================
void UiManager::renderLauncher(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);

    constexpr ImGuiWindowFlags kRootFlags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::Begin("##XcitedLauncherRoot", nullptr, kRootFlags);
    ImGui::PopStyleVar(3);

    handleLauncherGamepadShortcuts(config, viewState, callbacks);

    const bool showControllerBar =
        (vp->Size.x >= 720.0f) &&
#ifdef __ANDROID__
        (viewState.connectedGamepads > 0);
#else
        (handheldMode_ || (viewState.connectedGamepads > 0));
#endif
    const float footerBarH = showControllerBar ? (42.0f * uiScale_) : 0.0f;

    if (!viewState.auth.signedIn) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCanvas);
        ImGui::BeginChild("##SignInArea", ImVec2(0.0f, -footerBarH), ImGuiChildFlags_None);
        renderSignInView(viewState, callbacks);
        ImGui::EndChild();
        ImGui::PopStyleColor();
        if (showControllerBar) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float y = vp->Pos.y + vp->Size.y - footerBarH;
            dl->AddLine(ImVec2(vp->Pos.x, y), ImVec2(vp->Pos.x + vp->Size.x, y), toU32(kColBorder), 1.0f);
            renderControllerHintBar(viewState);
        }
        ImGui::End();
        return;
    }

    ImDrawList* rootDl = ImGui::GetWindowDrawList();

    if (handheldMode_) {
        // Full-width Mobile / Handheld Console Top Bar
        renderHandheldTopBar(viewState, callbacks);
        const float topLineY = ImGui::GetCursorScreenPos().y;
        rootDl->AddLine(ImVec2(vp->Pos.x, topLineY), ImVec2(vp->Pos.x + vp->Size.x, topLineY), toU32(kColBorder), 1.0f);
    } else {
        const float sidebarW = 232.0f;

        // Left Sidebar Rail (Desktop layout)
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSidebar);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 18.0f));
        ImGui::BeginChild("##Sidebar", ImVec2(sidebarW, -footerBarH), ImGuiChildFlags_AlwaysUseWindowPadding);
        renderSidebar(viewState, callbacks);
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor();

        // Vertical hairline divider between sidebar and canvas
        rootDl->AddLine(ImVec2(vp->Pos.x + sidebarW, vp->Pos.y),
                        ImVec2(vp->Pos.x + sidebarW, vp->Pos.y + vp->Size.y - footerBarH),
                        toU32(kColBorder), 1.0f);
        ImGui::SameLine(0.0f, 0.0f);
    }

    // Main Content Canvas
    const bool narrowCanvas = (vp->Size.x < 640.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCanvas);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(narrowCanvas ? 14.0f : (handheldMode_ ? 24.0f * uiScale_ : 28.0f),
                               narrowCanvas ? 14.0f : (handheldMode_ ? 18.0f * uiScale_ : 24.0f)));
    ImGui::BeginChild("##MainCanvas", ImVec2(0.0f, -footerBarH), ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        // Active Connection / Error Banner at top of canvas
        const bool isConnecting =
            viewState.sessionState == SessionState::Authenticating ||
            viewState.sessionState == SessionState::Provisioning ||
            viewState.sessionState == SessionState::WaitingForConsoleAuth ||
            viewState.sessionState == SessionState::NegotiatingWebRTC ||
            viewState.sessionState == SessionState::ConnectingICE;

        if (isConnecting || viewState.sessionState == SessionState::Error) {
            const bool isErr = (viewState.sessionState == SessionState::Error);
            const ImVec4 bannerBg = isErr ? ImVec4(0.28f, 0.08f, 0.09f, 1.0f) : ImVec4(0.06f, 0.20f, 0.12f, 1.0f);
            const ImVec4 bannerBd = isErr ? ImVec4(0.94f, 0.27f, 0.27f, 0.45f) : ImVec4(0.133f, 0.820f, 0.392f, 0.45f);
            const float bannerH = 56.0f * uiScale_;

            ImGui::PushStyleColor(ImGuiCol_ChildBg, bannerBg);
            ImGui::PushStyleColor(ImGuiCol_Border, bannerBd);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * uiScale_, 12.0f * uiScale_));
            ImGui::BeginChild("##SessionBanner", ImVec2(0.0f, bannerH), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 sp = ImGui::GetCursorScreenPos();
                if (isConnecting) {
                    const float pulse = 0.55f + 0.45f * std::sin(static_cast<float>(monotonicNowSec()) * 6.0f);
                    dl->AddCircleFilled(ImVec2(sp.x + 8.0f, sp.y + 14.0f * uiScale_), 5.5f * uiScale_,
                                        ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, pulse)), 14);
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 24.0f * uiScale_);
                }
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 3.0f * uiScale_);
                ImGui::PushFont(fontSemibold_);
                ImGui::TextUnformatted(viewState.sessionStatusText.empty() ? "Connecting..." : viewState.sessionStatusText.c_str());
                ImGui::PopFont();

                const float cancelW = 112.0f * uiScale_;
                ImGui::SameLine(ImGui::GetWindowWidth() - cancelW - 18.0f * uiScale_);
                ImGui::SetCursorPosY((bannerH - 34.0f * uiScale_) * 0.5f);
                if (fluentSecondaryButton(isConnecting ? "Cancel" : "Dismiss", ImVec2(cancelW, 34.0f * uiScale_), true)) {
                    viewState.sessionState = SessionState::Disconnected;
                    viewState.sessionStatusText.clear();
                    if (callbacks.onDisconnect) callbacks.onDisconnect();
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
            ImGui::Spacing();
        }

        renderUpdateBanner(viewState, callbacks);

        switch (activeNav_) {
            case 0: renderConsolesView(config, viewState, callbacks); break;
            case 1: renderSettingsView(config, viewState, callbacks); break;
            case 2: renderLogsView(viewState, true); break;
            default: renderConsolesView(config, viewState, callbacks); break;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    if (showControllerBar) {
        const float y = vp->Pos.y + vp->Size.y - footerBarH;
        rootDl->AddLine(ImVec2(vp->Pos.x, y), ImVec2(vp->Pos.x + vp->Size.x, y), toU32(kColBorder), 1.0f);
        renderControllerHintBar(viewState);
    }

    ImGui::End();
}

void UiManager::renderSidebar(UiViewState& viewState, const UiCallbacks& callbacks) {
    // Brand Header (Embedded Logo + Wordmark)
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (void* texId = logoImGuiTextureId()) {
            ImGui::Image(reinterpret_cast<ImTextureID>(texId), ImVec2(38.0f, 38.0f));
        } else {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p, ImVec2(p.x + 38.0f, p.y + 38.0f), toU32(kColEmeraldDeep), 9.0f);
            drawIconGuide(dl, ImVec2(p.x + 19.0f, p.y + 19.0f), 11.0f, IM_COL32(255, 255, 255, 255));
            ImGui::Dummy(ImVec2(38.0f, 38.0f));
        }

        ImGui::SameLine(0.0f, 11.0f);
        ImGui::BeginGroup();
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColTextPrimary, "XcitedStream");
        ImGui::PopFont();
        ImGui::PushFont(fontSmall_);
        const std::string verTag = AutoUpdater::currentCommit();
#ifdef _WIN32
        ImGui::TextColored(kColEmeraldHi, "D3D11 · v%s (%s)", AutoUpdater::currentVersion().c_str(), verTag.c_str());
#elif defined(__APPLE__)
        ImGui::TextColored(kColEmeraldHi, "macOS · v%s (%s)", AutoUpdater::currentVersion().c_str(), verTag.c_str());
#else
        ImGui::TextColored(kColEmeraldHi, "Linux · v%s (%s)", AutoUpdater::currentVersion().c_str(), verTag.c_str());
#endif
        ImGui::PopFont();
        ImGui::EndGroup();
    }

    ImGui::Dummy(ImVec2(0.0f, 14.0f));

    // Navigation Items
    char consoleCount[32]{};
    if (!viewState.consoles.empty()) {
        std::snprintf(consoleCount, sizeof(consoleCount), "%zu", viewState.consoles.size());
    }
    if (fluentNavItem("##nav_consoles", drawIconConsole, "Consoles", activeNav_ == 0,
                      consoleCount[0] ? consoleCount : nullptr, fontSemibold_)) {
        activeNav_ = 0;
    }

    if (fluentNavItem("##nav_settings", drawIconSettings, "Settings", activeNav_ == 1, nullptr, fontSemibold_)) {
        activeNav_ = 1;
    }

    if (fluentNavItem("##nav_logs", drawIconLogs, "Logs", activeNav_ == 2, nullptr, fontSemibold_)) {
        activeNav_ = 2;
    }

    // Push Hardware & Profile Footer to bottom of sidebar
    const float footerH = 148.0f;
    const float remY = ImGui::GetContentRegionAvail().y - footerH;
    if (remY > 8.0f) {
        ImGui::Dummy(ImVec2(0.0f, remY));
    }

    // Hardware Status Compact Card
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSurface);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::BeginChild("##HwCard", ImVec2(0.0f, 66.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        ImGui::PushFont(fontSmall_);
        std::string gpuLabel = viewState.gpuAdapterName.empty() ? "Direct3D 11 GPU" : viewState.gpuAdapterName;
        if (gpuLabel.rfind("NVIDIA GeForce ", 0) == 0) {
            gpuLabel = gpuLabel.substr(15); // "RTX 4070 SUPER" fits cleanly!
        }
        ImGui::TextColored(kColInfo, "%s", gpuLabel.c_str());

        if (viewState.connectedGamepads > 0) {
            ImGui::TextColored(kColEmeraldHi, "%d Gamepad%s%s",
                               viewState.connectedGamepads,
                               viewState.connectedGamepads > 1 ? "s" : "",
                               viewState.hasImpulseTriggers ? " · GI" : "");
        } else {
            ImGui::TextColored(kColTextMuted, "No controller detected");
        }
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    ImGui::Spacing();

    // Signed-In Account Card
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 10.0f));
    ImGui::BeginChild("##UserCard", ImVec2(0.0f, 70.0f), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float avR = 16.0f;
        const ImVec2 avCenter(p.x + avR, p.y + avR + 2.0f);
        dl->AddCircleFilled(avCenter, avR, toU32(kColEmeraldTint), 24);
        dl->AddCircle(avCenter, avR, toU32(kColEmerald), 24, 1.5f);

        char initial[2] = { viewState.auth.gamertag.empty() ? 'X' : static_cast<char>(std::toupper(static_cast<unsigned char>(viewState.auth.gamertag[0]))), '\0' };
        ImGui::PushFont(fontSemibold_);
        const ImVec2 iniSz = ImGui::CalcTextSize(initial);
        dl->AddText(ImVec2(avCenter.x - iniSz.x * 0.5f, avCenter.y - iniSz.y * 0.5f), toU32(kColEmeraldHi), initial);
        ImGui::PopFont();

        ImGui::SetCursorPos(ImVec2(48.0f, 10.0f));
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted(viewState.auth.gamertag.c_str());
        ImGui::PopFont();

        ImGui::SetCursorPos(ImVec2(48.0f, 34.0f));
        ImGui::PushFont(fontSmall_);
        if (fluentSecondaryButton("Sign Out", ImVec2(82.0f, 24.0f), false)) {
            if (callbacks.onSignOut) callbacks.onSignOut();
        }
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

// ============================================================================
// Sign-In Screen (Centered Hero Card with Embedded Logo)
// ============================================================================
void UiManager::renderSignInView(UiViewState& viewState, const UiCallbacks& callbacks) {
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const bool narrow = (avail.x < 560.0f);
    const float marginX = narrow ? 16.0f : 24.0f;
    const float cardW = std::min(viewState.deviceCodeActive ? 620.0f : 500.0f,
                                 std::max(260.0f, avail.x - marginX * 2.0f));
    const float estH = viewState.deviceCodeActive ? 410.0f : 310.0f;
#ifdef __ANDROID__
    const float minTopY = 44.0f;
#else
    const float minTopY = 24.0f;
#endif

    ImGui::SetCursorPos(ImVec2(
        std::max(marginX, (avail.x - cardW) * 0.5f),
        std::max(minTopY, (avail.y - estH) * 0.42f)));

    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleColor(ImGuiCol_Border, kColBorderStrong);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(narrow ? 20.0f : 32.0f, narrow ? 22.0f : 26.0f));
    ImGui::BeginChild("##SignInCard", ImVec2(cardW, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        const float innerW = ImGui::GetContentRegionAvail().x;
        // Centered 64x64 Logo
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (innerW - 64.0f) * 0.5f));
        if (void* texId = logoImGuiTextureId()) {
            ImGui::Image(reinterpret_cast<ImTextureID>(texId), ImVec2(64.0f, 64.0f));
        } else {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p, ImVec2(p.x + 64.0f, p.y + 64.0f), toU32(kColEmeraldDeep), 14.0f);
            drawIconGuide(dl, ImVec2(p.x + 32.0f, p.y + 32.0f), 18.0f, IM_COL32(255, 255, 255, 255));
            ImGui::Dummy(ImVec2(64.0f, 64.0f));
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::PushFont(fontHeading_);
        const char* heading = "Sign in to XcitedStream";
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (innerW - ImGui::CalcTextSize(heading).x) * 0.5f));
        ImGui::TextUnformatted(heading);
        ImGui::PopFont();

        ImGui::PushFont(fontSmall_);
        const char* sub = "Connect your Xbox account for native 1440p Remote Play.";
        if (ImGui::CalcTextSize(sub).x < innerW) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (innerW - ImGui::CalcTextSize(sub).x) * 0.5f);
            ImGui::TextColored(kColTextMuted, "%s", sub);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
            ImGui::TextWrapped("%s", sub);
            ImGui::PopStyleColor();
        }
        ImGui::PopFont();

        ImGui::Dummy(ImVec2(0.0f, 14.0f));

        if (!viewState.deviceCodeActive) {
            if (fluentPrimaryButton("Sign In with Microsoft", ImVec2(-1.0f, 46.0f), false)) {
                if (callbacks.onStartSignIn) callbacks.onStartSignIn();
            }
        } else {
            const std::string verifyUrl = viewState.deviceCode.verificationUri.empty()
                                              ? "https://www.microsoft.com/link"
                                              : viewState.deviceCode.verificationUri;
            if (cachedQrUrl_ != verifyUrl) {
                cachedQrUrl_ = verifyUrl;
                cachedQr_ = QrCode::encode(verifyUrl);
            }

            // Show side-by-side QR on desktop/handhelds; on phones or narrow screens go full-width one-tap browser flow
#ifdef __ANDROID__
            const bool showSideQr = false;
#else
            const bool showSideQr = (!narrow && cachedQr_.valid());
#endif
            if (showSideQr) {
                drawQrCodeWidget(cachedQr_, 144.0f);
                ImGui::SameLine(0.0f, 20.0f);
            }

            // Device code box + browser button
            ImGui::BeginGroup();
            {
                const float rightW = ImGui::GetContentRegionAvail().x;
                ImGui::PushFont(fontSmall_);
                ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
                ImGui::TextWrapped("%s", showSideQr ? "Scan QR with your phone or visit:" : "Tap below to copy your code and open:");
                ImGui::PopStyleColor();
                ImGui::TextColored(kColInfo, "%s", verifyUrl.c_str());
                ImGui::PopFont();

                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSurface);
                ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.133f, 0.820f, 0.392f, 0.40f));
                ImGui::BeginChild("##CodeBox", ImVec2(rightW, 56.0f), ImGuiChildFlags_Borders);
                {
                    ImGui::PushFont(fontTitle_);
                    const char* codeStr = viewState.deviceCode.userCode.c_str();
                    const ImVec2 sz = ImGui::CalcTextSize(codeStr);
                    ImGui::SetCursorPos(ImVec2(std::max(10.0f, (rightW - sz.x) * 0.5f),
                                               (56.0f - sz.y) * 0.5f));
                    ImGui::TextColored(kColEmeraldHi, "%s", codeStr);
                    ImGui::PopFont();
                }
                ImGui::EndChild();
                ImGui::PopStyleColor(2);

                ImGui::Dummy(ImVec2(0.0f, 8.0f));
                if (fluentPrimaryButton("Open Browser & Copy Code", ImVec2(rightW, 44.0f), false)) {
                    ImGui::SetClipboardText(viewState.deviceCode.userCode.c_str());
                    openUrlOrPath(verifyUrl);
                }
            }
            ImGui::EndGroup();
        }

        ImGui::Spacing();
        ImGui::PushFont(fontSmall_);
        if (!viewState.authStatusText.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
            ImGui::TextWrapped("%s", viewState.authStatusText.c_str());
            ImGui::PopStyleColor();
        }
        if (!viewState.auth.lastError.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, kColDanger);
            ImGui::TextWrapped("%s", viewState.auth.lastError.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

// ============================================================================
// Consoles / Home View (Quick Presets + Hero Console Card)
// ============================================================================
void UiManager::renderConsolesView(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks) {
    const float availW = ImGui::GetContentRegionAvail().x;
    const bool narrow = (availW < 600.0f);

    // Page Header
    ImGui::PushFont(fontTitle_);
    ImGui::TextUnformatted("Consoles");
    ImGui::PopFont();

    const float btnH = 38.0f * uiScale_;
    if (narrow) {
        ImGui::PushFont(fontSmall_);
        ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
#ifdef __ANDROID__
        ImGui::TextWrapped("Zero-copy MediaCodec H.264 & GLES 3.0 Remote Play.");
#else
        ImGui::TextWrapped("Stream directly from your Xbox over LAN.");
#endif
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        const float halfW = (availW - 10.0f) * 0.5f;
        if (fluentPrimaryButton(viewState.autoTuneRunning ? "Probing..." : "Auto-Tune", ImVec2(halfW, btnH), false)) {
            if (!viewState.autoTuneRunning && callbacks.onRunAutoTune) {
                callbacks.onRunAutoTune(true);
            }
        }
        ImGui::SameLine(0.0f, 10.0f);
        if (fluentSecondaryButton(viewState.loadingConsoles ? "Scanning..." : "Refresh", ImVec2(halfW, btnH))) {
            if (!viewState.loadingConsoles && callbacks.onRefreshConsoles) {
                callbacks.onRefreshConsoles();
            }
        }
    } else {
        const float autoW = 152.0f * uiScale_;
        const float refW = 120.0f * uiScale_;
        const float rightStart = std::max(220.0f * uiScale_, availW - (autoW + refW + 10.0f));
        ImGui::SameLine(rightStart);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
        if (fluentPrimaryButton(viewState.autoTuneRunning ? "Probing..." : "Auto-Tune", ImVec2(autoW, btnH), false)) {
            if (!viewState.autoTuneRunning && callbacks.onRunAutoTune) {
                callbacks.onRunAutoTune(true);
            }
        }
        ImGui::SameLine(0.0f, 10.0f);
        if (fluentSecondaryButton(viewState.loadingConsoles ? "Scanning..." : "Refresh", ImVec2(refW, btnH))) {
            if (!viewState.loadingConsoles && callbacks.onRefreshConsoles) {
                callbacks.onRefreshConsoles();
            }
        }

        ImGui::PushFont(fontSmall_);
        ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
#ifdef _WIN32
        ImGui::TextWrapped("Stream directly from your Xbox over LAN with zero-copy NVDEC & Flip Model VRR.");
#elif defined(__ANDROID__)
        ImGui::TextWrapped("Stream directly from your Xbox over LAN with zero-copy MediaCodec H.264 & GLES 3.0.");
#elif defined(__APPLE__)
        ImGui::TextWrapped("Stream directly from your Xbox over LAN with Apple VideoToolbox hardware decode.");
#elif defined(__aarch64__) || defined(__arm64__)
        ImGui::TextWrapped("Stream directly from your Xbox over LAN with V4L2 M2M hardware decode & SteamOS Gamescope.");
#else
        ImGui::TextWrapped("Stream directly from your Xbox over LAN with AMD VA-API hardware decode & Gamescope VRR.");
#endif
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f * uiScale_));

    if (viewState.showAutoTuneCard) {
        renderAutoTuneCard(viewState, callbacks);
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
    }

    // Quick Stream Presets Strip (3-column on wide screens, stacked full-width on narrow phones)
    {
        const float gap = 10.0f * uiScale_;
        const float tileW = narrow ? availW : ((availW - gap * 2.0f) / 3.0f);
        const float tileH = (narrow ? 56.0f : 68.0f) * uiScale_;

        const bool isMaxQual = (config.video.resolution == ResolutionTier::Res1440p &&
                                config.video.aspectMode == AspectRatioMode::Pillarbox16x9 &&
                                config.video.maxBitrateKbps >= 30000);
        const bool isUltraLow = (config.video.resolution == ResolutionTier::Res1080pHQ &&
                                 config.video.forceLowLatencyJitter && !config.video.vsync);
        const bool isUltrawide = (config.video.aspectMode == AspectRatioMode::ZoomCrop);

        bool presetApplied = false;
        if (fluentPresetTile("##p_max", "1440p Max Quality", "2560x1440 · 35 Mbps · CAS", isMaxQual,
                             ImVec2(tileW, tileH), fontSemibold_, fontSmall_)) {
            config.video.resolution = ResolutionTier::Res1440p;
            config.video.codecProfile = CodecProfilePreference::H264High;
            config.video.maxBitrateKbps = 35000;
            config.video.upscaler = UpscalerMode::FidelityFXCAS;
            config.video.aspectMode = AspectRatioMode::Pillarbox16x9;
            config.video.forceLowLatencyJitter = true;
            presetApplied = true;
        }
        if (!narrow) ImGui::SameLine(0.0f, gap);
        if (fluentPresetTile("##p_lat", "Ultra-Low Latency", "1080p HQ · VRR · 0-Frame LAN", isUltraLow,
                             ImVec2(tileW, tileH), fontSemibold_, fontSmall_)) {
            config.video.resolution = ResolutionTier::Res1080pHQ;
            config.video.codecProfile = CodecProfilePreference::H264High;
            config.video.maxBitrateKbps = 25000;
            config.video.upscaler = UpscalerMode::FidelityFXCAS;
            config.video.allowTearing = true;
            config.video.vsync = false;
            config.video.forceLowLatencyJitter = true;
            presetApplied = true;
        }
        if (!narrow) ImGui::SameLine(0.0f, gap);
        if (fluentPresetTile("##p_uw", handheldMode_ ? "Full Screen Fill" : "21:9 Ultrawide Fill",
                             handheldMode_ ? "1080p HQ · Zoom Crop · Fill" : "1440p · Zoom Crop · Full Screen", isUltrawide,
                             ImVec2(tileW, tileH), fontSemibold_, fontSmall_)) {
            config.video.resolution = handheldMode_ ? ResolutionTier::Res1080pHQ : ResolutionTier::Res1440p;
            config.video.aspectMode = AspectRatioMode::ZoomCrop;
            config.video.upscaler = UpscalerMode::FidelityFXCAS;
            presetApplied = true;
        }

        if (presetApplied && callbacks.onConfigChanged) {
            callbacks.onConfigChanged();
        }
    }

    ImGui::Dummy(ImVec2(0.0f, 10.0f * uiScale_));

    if (viewState.consoles.empty()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f * uiScale_, 24.0f * uiScale_));
        ImGui::BeginChild("##NoConsoles", ImVec2(0.0f, 136.0f * uiScale_), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
        {
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted(viewState.loadingConsoles ? "Discovering your Xbox consoles..." : "No consoles found");
            ImGui::PopFont();
            ImGui::Spacing();
            ImGui::PushFont(fontSmall_);
            ImGui::TextWrapped("Make sure Remote Features are enabled on your Xbox console and press Y or click Refresh.");
            ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        return;
    }

    // Console Hero Cards
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##ConsoleList", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
    applyRightStickScroll();
    for (size_t i = 0; i < viewState.consoles.size(); ++i) {
        const auto& c = viewState.consoles[i];
        ImGui::PushID(static_cast<int>(i));

        const float cardH = narrow ? 0.0f : (152.0f * uiScale_);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
        ImGui::PushStyleColor(ImGuiCol_Border, kColBorderStrong);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2((narrow ? 16.0f : 20.0f) * uiScale_, (narrow ? 16.0f : 18.0f) * uiScale_));
        ImGui::BeginChild("##HeroConsoleCard", ImVec2(0.0f, cardH),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding |
                              (narrow ? ImGuiChildFlags_AutoResizeY : ImGuiChildFlags_None));
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 winPos = ImGui::GetWindowPos();
            const ImVec2 winSz = ImGui::GetWindowSize();

            // Subtle emerald ambient gradient bar along top edge of card (inset from rounded corners)
            dl->AddRectFilledMultiColor(
                ImVec2(winPos.x + 14.0f, winPos.y + 1.0f),
                ImVec2(winPos.x + winSz.x - 14.0f, winPos.y + 3.5f),
                toU32(kColEmeraldHi, 0.85f), toU32(kColEmerald, 0.12f),
                toU32(kColEmerald, 0.0f), toU32(kColEmeraldHi, 0.15f));

            // Left Console Emblem Tile
            const float emSz = (narrow ? 46.0f : 64.0f) * uiScale_;
            const ImVec2 emPos = ImGui::GetCursorScreenPos();
            dl->AddRectFilled(emPos, ImVec2(emPos.x + emSz, emPos.y + emSz), toU32(kColSurface), 12.0f);
            dl->AddRect(emPos, ImVec2(emPos.x + emSz, emPos.y + emSz),
                        toU32(ImVec4(0.133f, 0.820f, 0.392f, 0.25f)), 12.0f, 0, 1.0f);
            drawIconConsole(dl, ImVec2(emPos.x + emSz * 0.5f, emPos.y + emSz * 0.5f), (narrow ? 13.0f : 17.0f) * uiScale_, toU32(kColEmeraldHi));
            ImGui::Dummy(ImVec2(emSz, emSz));

            // Console Metadata Column
            ImGui::SameLine(0.0f, (narrow ? 12.0f : 18.0f) * uiScale_);
            ImGui::BeginGroup();
            {
                ImGui::PushFont(fontHeading_);
                ImGui::TextUnformatted(c.deviceName.empty() ? "Xbox Console" : c.deviceName.c_str());
                ImGui::PopFont();

                if (!narrow && !config.lastConsoleId.empty() && config.lastConsoleId == c.serverId) {
                    ImGui::SameLine(0.0f, 10.0f);
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
                    ImGui::PushFont(fontSmall_);
                    const ImVec4 infoBd(0.22f, 0.74f, 0.97f, 0.35f);
                    drawPillBadge("Last Used", ImVec4(0.22f, 0.74f, 0.97f, 0.14f), kColInfo, &infoBd);
                    ImGui::PopFont();
                }

                ImGui::PushFont(fontSmall_);
                if (narrow) {
                    ImGui::TextColored(kColTextMuted, "%s", c.consoleType.c_str());
                } else {
                    ImGui::TextColored(kColTextMuted, "%s  ·  ID %s", c.consoleType.c_str(), c.serverId.c_str());
                }
                ImGui::PopFont();

                if (!narrow) {
                    ImGui::Dummy(ImVec2(0.0f, 6.0f * uiScale_));
                    ImGui::PushFont(fontSmall_);
                    const bool isOn = (c.powerState == "On");
                    const bool isStandby = (c.powerState == "ConnectedStandby");
                    const ImVec4 pBg = isOn ? ImVec4(0.086f, 0.639f, 0.290f, 0.20f)
                                            : (isStandby ? ImVec4(0.961f, 0.698f, 0.212f, 0.16f) : kColControlBg);
                    const ImVec4 pTx = isOn ? kColEmeraldHi : (isStandby ? kColWarn : kColTextMuted);
                    const ImVec4 pBd = isOn ? ImVec4(0.133f, 0.820f, 0.392f, 0.42f) : kColBorder;
                    drawPillBadge(c.powerState.empty() ? "Unknown" : c.powerState.c_str(), pBg, pTx, &pBd);

                    if (c.outOfHomeWarning) {
                        ImGui::SameLine(0.0f, 6.0f);
                        drawPillBadge("Remote WAN", ImVec4(0.22f, 0.74f, 0.97f, 0.14f), kColInfo);
                    }
                    if (c.isDevKit) {
                        ImGui::SameLine(0.0f, 6.0f);
                        drawPillBadge("DevKit", ImVec4(0.66f, 0.48f, 0.97f, 0.16f), kColPurple);
                    }

                    char specPill[64];
                    std::snprintf(specPill, sizeof(specPill), "%s · %u Mbps · %s",
                                  resolutionShortName(config.video.resolution),
                                  config.video.maxBitrateKbps / 1000,
                                  upscalerShortName(config.video.upscaler));
                    ImGui::SameLine(0.0f, 6.0f);
                    drawPillBadge(specPill, kColSurface, kColTextMuted, &kColBorder);
                    ImGui::PopFont();
                }
            }
            ImGui::EndGroup();

            if (narrow) {
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                ImGui::PushFont(fontSmall_);
                const bool isOn = (c.powerState == "On");
                const bool isStandby = (c.powerState == "ConnectedStandby");
                const ImVec4 pBg = isOn ? ImVec4(0.086f, 0.639f, 0.290f, 0.20f)
                                        : (isStandby ? ImVec4(0.961f, 0.698f, 0.212f, 0.16f) : kColControlBg);
                const ImVec4 pTx = isOn ? kColEmeraldHi : (isStandby ? kColWarn : kColTextMuted);
                const ImVec4 pBd = isOn ? ImVec4(0.133f, 0.820f, 0.392f, 0.42f) : kColBorder;
                const char* pLabel = isStandby ? "Standby" : (c.powerState.empty() ? "Unknown" : c.powerState.c_str());
                drawPillBadge(pLabel, pBg, pTx, &pBd);

                char specPill[64];
                std::snprintf(specPill, sizeof(specPill), "%s · %u Mbps",
                              resolutionShortName(config.video.resolution),
                              config.video.maxBitrateKbps / 1000);
                ImGui::SameLine(0.0f, 6.0f);
                drawPillBadge(specPill, kColSurface, kColTextMuted, &kColBorder);
                ImGui::PopFont();
            }

            // Stream CTA (full-width stacked on phones; right-aligned on tablets/desktops)
            const float ctaH = 48.0f * uiScale_;
            const char* btnLabel = (c.powerState == "ConnectedStandby") ? "Wake & Stream" : "Stream Now";
            ImGui::PushFont(fontSemibold_);
            if (i == 0 && focusContentNextFrame_) {
                ImGui::SetKeyboardFocusHere();
                focusContentNextFrame_ = false;
            }
            if (narrow) {
                ImGui::Dummy(ImVec2(0.0f, 10.0f));
                if (fluentPrimaryButton(btnLabel, ImVec2(-1.0f, ctaH), true)) {
                    if (callbacks.onConnectConsole) callbacks.onConnectConsole(c);
                }
            } else {
                const float ctaW = 190.0f * uiScale_;
                ImGui::SetCursorPos(ImVec2(winSz.x - ctaW - 20.0f * uiScale_, (cardH - ctaH) * 0.5f));
                if (fluentPrimaryButton(btnLabel, ImVec2(ctaW, ctaH), true)) {
                    if (callbacks.onConnectConsole) callbacks.onConnectConsole(c);
                }
            }
            ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::Spacing();
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

// ============================================================================
// Auto-Tune Hardware / Host / Network Diagnostics Card
// ============================================================================
void UiManager::renderAutoTuneCard(UiViewState& viewState, const UiCallbacks& callbacks) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.133f, 0.820f, 0.392f, 0.38f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 16.0f));
    ImGui::BeginChild("##AutoTuneCard", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        if (viewState.autoTuneRunning) {
            ImGui::PushFont(fontSemibold_);
            ImGui::TextColored(kColEmeraldHi, "Running Host, Client & Network Auto-Tune Suite...");
            ImGui::PopFont();
            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "Probing display VRR/resolution, NVDEC hardware, active Ethernet/Wi-Fi link speed, and Xbox signaling RTT/jitter...");
            ImGui::PopFont();
        } else if (viewState.autoTuneReport.completed) {
            const auto& rep = viewState.autoTuneReport;

            // Header row: Tier + Score pill + Action buttons
            ImGui::PushFont(fontHeading_);
            ImGui::TextUnformatted("Auto-Tune Report");
            ImGui::PopFont();
            ImGui::SameLine(0.0f, 12.0f);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
            ImGui::PushFont(fontSmall_);
            char scorePill[64];
            std::snprintf(scorePill, sizeof(scorePill), "%d/100 · %s", rep.overallScore, rep.summaryTier.c_str());
            const ImVec4 emBd(0.133f, 0.820f, 0.392f, 0.45f);
            drawPillBadge(scorePill, ImVec4(0.086f, 0.639f, 0.290f, 0.20f), kColEmeraldHi, &emBd);
            ImGui::PopFont();

            const float cardInnerW = ImGui::GetContentRegionAvail().x;
            const bool narrowCard = (cardInnerW < 620.0f);
            const float atBtnH = 34.0f * uiScale_;
            if (narrowCard) {
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                const float wApply = cardInnerW * 0.48f;
                const float wOther = (cardInnerW - wApply - 12.0f) * 0.5f;
                if (fluentPrimaryButton("Apply Optimal", ImVec2(wApply, atBtnH), false)) {
                    if (callbacks.onApplyAutoTune) callbacks.onApplyAutoTune();
                }
                ImGui::SameLine(0.0f, 6.0f);
                if (fluentSecondaryButton("Re-Run", ImVec2(wOther, atBtnH))) {
                    if (callbacks.onRunAutoTune) callbacks.onRunAutoTune(false);
                }
                ImGui::SameLine(0.0f, 6.0f);
                if (fluentSecondaryButton("Hide", ImVec2(wOther, atBtnH))) {
                    viewState.showAutoTuneCard = false;
                }
            } else {
                const float applyW = 148.0f * uiScale_;
                const float rerunW = 90.0f * uiScale_;
                const float hideW = 72.0f * uiScale_;
                const float totalBtnW = applyW + rerunW + hideW + 16.0f;
                ImGui::SameLine(std::max(380.0f * uiScale_, ImGui::GetWindowWidth() - totalBtnW - 20.0f * uiScale_));
                ImGui::SetCursorPosY(14.0f * uiScale_);
                if (fluentPrimaryButton("Apply Optimal", ImVec2(applyW, atBtnH), false)) {
                    if (callbacks.onApplyAutoTune) callbacks.onApplyAutoTune();
                }
                ImGui::SameLine(0.0f, 8.0f);
                if (fluentSecondaryButton("Re-Run", ImVec2(rerunW, atBtnH))) {
                    if (callbacks.onRunAutoTune) callbacks.onRunAutoTune(false);
                }
                ImGui::SameLine(0.0f, 8.0f);
                if (fluentSecondaryButton("Hide", ImVec2(hideW, atBtnH))) {
                    viewState.showAutoTuneCard = false;
                }
            }

            drawHairlineDivider();

            // 3 Probe Summary Tiles (Host | Client | Network)
            const float gap = 10.0f * uiScale_;
            const float colW = narrowCard ? cardInnerW : ((cardInnerW - gap * 2.0f) / 3.0f);
            const float tileH = (narrowCard ? 72.0f : 82.0f) * uiScale_;

            auto drawProbeTile = [&](const char* id, const char* title, const std::string& line1, const std::string& line2, const ImVec4& accent) {
                ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSurface);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
                ImGui::BeginChild(id, ImVec2(colW, tileH),
                                  ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NoScrollbar);
                ImGui::PushFont(fontSmall_);
                ImGui::TextColored(accent, "%s", title);
                ImGui::TextColored(kColTextPrimary, "%s", line1.c_str());
                ImGui::TextColored(kColTextMuted, "%s", line2.c_str());
                ImGui::PopFont();
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
            };

            const std::string hostL1 = rep.host.consoleName + " (" + rep.host.consoleType + ")";
            const std::string hostL2 = rep.host.outOfHomeWan ? "Remote WAN Path" : "Local Home LAN";
            drawProbeTile("##probe_host", "HOST CONSOLE", hostL1, hostL2, kColEmeraldHi);

            if (!narrowCard) ImGui::SameLine(0.0f, gap);
            std::string gpuShort = rep.client.isSteamFrame
                                       ? std::string("Steam Frame (VR Theater)")
                                       : (rep.client.isSteamDeck && !rep.client.steamDeckModel.empty()
                                              ? (rep.client.steamDeckModel + (rep.client.isDocked ? " (Docked)" : " (Handheld)"))
                                              : rep.client.gpuName);
            if (gpuShort.rfind("NVIDIA GeForce ", 0) == 0) gpuShort = gpuShort.substr(15);
#ifdef _WIN32
            const char* hwTag = rep.client.hardwareNvdec ? " · NVDEC" : " · SW";
#elif defined(__ANDROID__)
            const char* hwTag = rep.client.hardwareNvdec ? " · MediaCodec" : " · SW";
#elif defined(__APPLE__)
            const char* hwTag = rep.client.hardwareNvdec ? " · VideoToolbox" : " · SW";
#elif defined(__aarch64__) || defined(__arm64__)
            const char* hwTag = rep.client.hardwareNvdec ? " · V4L2 HW" : " · SW";
#else
            const char* hwTag = rep.client.hardwareNvdec ? " · VA-API" : " · SW";
#endif
            const std::string cliL1 = gpuShort + hwTag;
            const std::string cliL2 = std::to_string(rep.client.displayWidth) + "x" +
                                      std::to_string(rep.client.displayHeight) + " @ " +
                                      std::to_string(rep.client.displayRefreshHz) + "Hz" +
                                      (rep.client.tearingSupported ? " · VRR" : "");
            drawProbeTile("##probe_client", "CLIENT DEVICE", cliL1, cliL2, kColInfo);

            if (!narrowCard) ImGui::SameLine(0.0f, gap);
            std::string netL1 = rep.network.isWiredEthernet ? "Wired Ethernet"
                              : (rep.network.isWifi ? "Wi-Fi Wireless" : rep.network.adapterName);
            if (rep.network.linkSpeedMbps > 0) {
                netL1 += " · " + std::to_string(rep.network.linkSpeedMbps) + " Mbps";
            }
            if (rep.network.isWifi && rep.network.wifiSignalDbm < 0) {
                netL1 += " (" + std::to_string(rep.network.wifiSignalDbm) + " dBm)";
            }
            char netL2[96];
            if (rep.network.probeSucceeded) {
                std::snprintf(netL2, sizeof(netL2), "Signaling %.1f ms · Jitter %.1f ms · Loss %.0f%%",
                              rep.network.signalingRttMs, rep.network.signalingJitterMs, rep.network.signalingLossPct);
            } else {
                std::snprintf(netL2, sizeof(netL2), "Adapter: %s", rep.network.adapterName.c_str());
            }
            drawProbeTile("##probe_net", "NETWORK", netL1, netL2,
                          rep.network.isWiredEthernet ? kColEmeraldHi : kColWarn);

            ImGui::Spacing();

            // Compact Recommendations List
            ImGui::PushTextWrapPos(0.0f);
            for (const auto& d : rep.decisions) {
                ImGui::PushFont(fontSemibold_);
                ImGui::TextColored(kColTextPrimary, "%s:", d.setting.c_str());
                ImGui::PopFont();
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::PushFont(fontSemibold_);
                ImGui::TextColored(kColEmeraldHi, "%s", d.value.c_str());
                ImGui::PopFont();
                ImGui::PushFont(fontSmall_);
                ImGui::TextColored(kColTextMuted, "    %s", d.reason.c_str());
                ImGui::PopFont();
            }
            ImGui::PopTextWrapPos();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

// ============================================================================
// Settings & Unlocks View (Category Sub-Tabs + Fluent Setting Cards)
// ============================================================================
void UiManager::renderSettingsView(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks) {
    ImGui::PushFont(fontTitle_);
    ImGui::TextUnformatted("Settings & Unlocks");
    ImGui::PopFont();

    const float availW = ImGui::GetContentRegionAvail().x;
    const bool narrow = (availW < 600.0f);
    const float atH = 38.0f * uiScale_;
    if (narrow) {
        ImGui::PushFont(fontSmall_);
        ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
        ImGui::TextWrapped("Tune streaming unlocks, GPU upscaling, low-latency audio, and controller behavior.");
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        if (fluentPrimaryButton(viewState.autoTuneRunning ? "Running Suite..." : "Run Auto-Tune Suite", ImVec2(-1.0f, atH), false)) {
            if (!viewState.autoTuneRunning && callbacks.onRunAutoTune) {
                callbacks.onRunAutoTune(false);
            }
        }
    } else {
        const float atW = 216.0f * uiScale_;
        ImGui::SameLine(std::max(300.0f * uiScale_, availW - atW));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
        if (fluentPrimaryButton(viewState.autoTuneRunning ? "Running Suite..." : "Run Auto-Tune Suite", ImVec2(atW, atH), false)) {
            if (!viewState.autoTuneRunning && callbacks.onRunAutoTune) {
                callbacks.onRunAutoTune(false);
            }
        }

        ImGui::PushFont(fontSmall_);
        ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
        ImGui::TextWrapped("Tune streaming unlocks, GPU upscaling, low-latency audio, and controller behavior.");
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f * uiScale_));

    if (viewState.showAutoTuneCard) {
        renderAutoTuneCard(viewState, callbacks);
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
    }

    const char* tabLabelsWide[] = { "Video & Upscaling", "Audio & Mic", "Input & Controller", "Capture & App" };
    const char* tabLabelsNarrow[] = { "Video", "Audio", "Input", "App" };
    const char** tabLabels = narrow ? tabLabelsNarrow : tabLabelsWide;
    const bool showBumpers = !narrow && (handheldMode_ || (viewState.connectedGamepads > 0));
    const float segH = 40.0f * uiScale_;
    if (showBumpers) {
        const float bumperReserve = 108.0f * uiScale_;
        const float segW = std::min(760.0f * uiScale_, std::max(320.0f, availW - bumperReserve));
        const float startY = ImGui::GetCursorPosY();
        ImGui::SetCursorPosY(startY + (segH - 28.0f * uiScale_) * 0.5f);
        drawBumperChip("L2", fontSmall_);
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::SetCursorPosY(startY);
        ImGui::PushFont(fontSemibold_);
        fluentSegmentedControl("##settings_tabs", &activeSettingsTab_, tabLabels, 4, segW, segH, true);
        ImGui::PopFont();
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::SetCursorPosY(startY + (segH - 28.0f * uiScale_) * 0.5f);
        drawBumperChip("R2", fontSmall_);
        ImGui::SetCursorPosY(startY + segH + 8.0f);
    } else {
        ImGui::PushFont(fontSemibold_);
        fluentSegmentedControl("##settings_tabs", &activeSettingsTab_, tabLabels, 4,
                               std::min(680.0f, availW), segH, true);
        ImGui::PopFont();
    }
    ImGui::Dummy(ImVec2(0.0f, 4.0f));

    bool changed = false;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##SettingsContent", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);
    applyRightStickScroll();
    {
        if (focusContentNextFrame_) {
            ImGui::SetKeyboardFocusHere();
            focusContentNextFrame_ = false;
        }
        switch (activeSettingsTab_) {
            case 0: renderVideoSettingsCards(config, false, changed); break;
            case 1: renderAudioSettingsCards(config, false, changed); break;
            case 2: renderInputSettingsCards(config, false, changed); break;
            case 3: renderCaptureAppSettingsCards(config, viewState, callbacks, false, changed); break;
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    if (changed && callbacks.onConfigChanged) {
        callbacks.onConfigChanged();
    }
}

void UiManager::renderVideoSettingsCards(AppConfig& config, bool compact, bool& changed) {
    const bool narrowCards = compact || (ImGui::GetContentRegionAvail().x < 560.0f);
    auto beginCard = [&](const char* id, const char* title) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(narrowCards ? 14.0f : 20.0f, compact ? 12.0f : 16.0f));
        ImGui::BeginChild(id, ImVec2(0.0f, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColEmeraldHi, "%s", title);
        ImGui::PopFont();
        drawHairlineDivider();
    };
    auto endCard = [&]() {
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    };

    auto toggleRow = [&](const char* id, const char* title, const char* desc, bool* val) {
        const float startY = ImGui::GetCursorPosY();
        const float winPadR = ImGui::GetStyle().WindowPadding.x;
        const float textMaxX = std::max(140.0f, ImGui::GetWindowWidth() - winPadR - 72.0f);
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(textMaxX);
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        if (!compact && desc && *desc) {
            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "%s", desc);
            ImGui::PopFont();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        const float groupEndY = ImGui::GetCursorPosY();

        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - winPadR - 48.0f, startY + (compact ? 0.0f : 6.0f * uiScale_)));
        if (fluentToggleSwitch(id, val)) {
            changed = true;
        }
        ImGui::SetCursorPosY(std::max(groupEndY, startY + (compact ? 30.0f : 44.0f * uiScale_)));
    };

    // Card 1: Stream Quality & Unlocks
    const float segH = 36.0f * uiScale_;
    const float segSmallH = 34.0f * uiScale_;
    beginCard("##card_stream_unlocks", "Stream Quality & Network Unlocks");
    {
        const float cardW = ImGui::GetContentRegionAvail().x;
        const bool stackSliders = compact || (cardW < 560.0f);

        ImGui::PushFont(fontSmall_);
        ImGui::TextColored(kColTextMuted, "Resolution Tier");
        ImGui::PopFont();
        const char* resItemsWide[] = { "720p", "1080p", "1080p HQ", "1440p" };
        const char* resItemsNarrow[] = { "720p", "1080p", "1080 HQ", "1440p" };
        int resIdx = static_cast<int>(config.video.resolution);
        if (fluentSegmentedControl("##res_seg", &resIdx, (cardW < 360.0f) ? resItemsNarrow : resItemsWide, 4, 0.0f, segH, true)) {
            config.video.resolution = static_cast<ResolutionTier>(resIdx);
            changed = true;
        }

        if (!compact) {
            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "H.264 Codec Profile");
            ImGui::PopFont();
            const char* codecItems[] = { "High (Best)", "Main", "Baseline" };
            int codecIdx = static_cast<int>(config.video.codecProfile);
            if (fluentSegmentedControl("##codec_seg", &codecIdx, codecItems, 3, 0.0f, segSmallH, false)) {
                config.video.codecProfile = static_cast<CodecProfilePreference>(codecIdx);
                changed = true;
            }

            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "Device Identity Profile");
            ImGui::PopFont();
            const char* devItemsWide[] = { "Windows Desktop", "Samsung TV (High Bitrate)", "Xbox App Native" };
            const char* devItemsNarrow[] = { "Windows", "Samsung TV", "Xbox App" };
            int devIdx = static_cast<int>(config.video.deviceProfile);
            if (fluentSegmentedControl("##dev_seg", &devIdx, stackSliders ? devItemsNarrow : devItemsWide, 3, 0.0f, segSmallH, false)) {
                config.video.deviceProfile = static_cast<DeviceProfile>(devIdx);
                changed = true;
            }
        }

        drawHairlineDivider();
        const float sliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(340.0f * uiScale_, ImGui::GetContentRegionAvail().x * 0.55f);

        {
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("Max Bitrate Ceiling");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            int bitrateMbps = static_cast<int>(config.video.maxBitrateKbps / 1000);
            if (fluentSliderInt("##max_br", &bitrateMbps, 5, 50, "%d Mbps", sliderW)) {
                config.video.maxBitrateKbps = static_cast<uint32_t>(bitrateMbps) * 1000;
                changed = true;
            }
        }

        if (!compact) {
            ImGui::Spacing();
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("Keyframe Interval (0 = PLI Only)");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            int kfSec = static_cast<int>(config.video.keyframeIntervalSec);
            if (fluentSliderInt("##kf_sec", &kfSec, 0, 30, "%d s", sliderW)) {
                config.video.keyframeIntervalSec = static_cast<uint32_t>(kfSec);
                changed = true;
            }
        }

        drawHairlineDivider();
        toggleRow("##low_lat_jitter", "Low-Latency LAN Jitter Buffer",
                  "Flushes complete LAN frames immediately (0ms delay) with brief reorder window.",
                  &config.video.forceLowLatencyJitter);
        drawHairlineDivider();
        toggleRow("##rtcp_nack", "RTCP NACK Fast Packet Recovery",
                  "Requests 1-2ms UDP retransmission of lost packets instead of stalling for a keyframe.",
                  &config.video.enableRtcpNack);
    }
    endCard();

    // Card 2: GPU Post-Processing, Upscaling & Aspect Ratio
    beginCard("##card_gpu_uw", handheldMode_ ? "GPU Upscaling & Display" : "GPU Upscaling, Display & 21:9 Ultrawide");
    {
        const float cardW = ImGui::GetContentRegionAvail().x;
        const bool stackSliders = compact || (cardW < 560.0f);

        ImGui::PushFont(fontSmall_);
        ImGui::TextColored(kColTextMuted, "Post-Process Upscaler");
        ImGui::PopFont();
#ifdef _WIN32
        const char* upItems[] = { "Bilinear", "Lanczos3", "FidelityFX CAS", "RTX VSR" };
        const int upCount = 4;
#else
        const char* upItemsWide[] = { "Bilinear", "Lanczos3", "FidelityFX CAS" };
        const char* upItemsNarrow[] = { "Bilinear", "Lanczos3", "CAS" };
        const char** upItems = stackSliders ? upItemsNarrow : upItemsWide;
        const int upCount = 3;
#endif
        int upIdx = std::clamp(static_cast<int>(config.video.upscaler), 0, upCount - 1);
        if (fluentSegmentedControl("##up_seg", &upIdx, upItems, upCount, 0.0f, segH, true)) {
            config.video.upscaler = static_cast<UpscalerMode>(upIdx);
            if (config.video.upscaler == UpscalerMode::NvidiaRtxVSR) {
                config.video.enableRtxVsr = true;
            }
            changed = true;
        }

        const float sliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(340.0f * uiScale_, ImGui::GetContentRegionAvail().x * 0.55f);
        if (config.video.upscaler == UpscalerMode::FidelityFXCAS || !compact) {
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("CAS Sharpness");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            if (fluentSliderFloat("##cas_sharp", &config.video.casSharpness, 0.0f, 1.0f, "%.2f", sliderW)) {
                changed = true;
            }
        }

#ifdef _WIN32
        drawHairlineDivider();
        toggleRow("##rtx_vsr", "NVIDIA RTX Video Super Resolution",
                  "Hardware Tensor Core upscaling when output exceeds stream resolution.",
                  &config.video.enableRtxVsr);

        if (config.video.enableRtxVsr) {
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("RTX VSR Quality Level");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            if (fluentSliderInt("##vsr_qual", &config.video.rtxVsrQuality, 1, 4, "Level %d", sliderW)) {
                changed = true;
            }
        }
#endif

        drawHairlineDivider();
        ImGui::PushFont(fontSmall_);
        ImGui::TextColored(kColTextMuted, "Cinema Color & VR Immersion (Live GPU Grade)");
        ImGui::PopFont();
        {
            ImGui::PushID("cinema_grade_presets");
            const float gap = 6.0f * uiScale_;
            const float btnW = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
            const float btnH = compact ? 30.0f * uiScale_ : 32.0f;
            if (fluentSecondaryButton("Neutral", ImVec2(btnW, btnH))) {
                config.video.vibrance = 0.0f;
                config.video.contrastBoost = 0.0f;
                config.video.theaterAmbientGlow = false;
                changed = true;
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentSecondaryButton(stackSliders ? "OLED Punch" : "VR LCD Punch", ImVec2(btnW, btnH))) {
                config.video.vibrance = 0.14f;
                config.video.contrastBoost = 0.08f;
                config.video.theaterAmbientGlow = true;
                changed = true;
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentSecondaryButton(stackSliders ? "Vivid" : "Vivid Cinema", ImVec2(btnW, btnH))) {
                config.video.vibrance = 0.28f;
                config.video.contrastBoost = 0.14f;
                config.video.theaterAmbientGlow = true;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::Spacing();
        {
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("Color Vibrance");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            if (fluentSliderFloat("##vid_vibrance", &config.video.vibrance, 0.0f, 0.50f, "%.2f", sliderW)) {
                changed = true;
            }
        }
        {
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("Contrast / Black Punch");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            if (fluentSliderFloat("##vid_contrast", &config.video.contrastBoost, 0.0f, 0.25f, "%.2f", sliderW)) {
                changed = true;
            }
        }
        toggleRow("##theater_ambilight", "Theater Ambient Glow (Ambilight)",
                  "Soft live edge-color glow in pillarbox/letterbox margins (ideal for VR theater & 16:10).",
                  &config.video.theaterAmbientGlow);

        drawHairlineDivider();
        ImGui::PushFont(fontSmall_);
        ImGui::TextColored(kColTextMuted, handheldMode_ ? "Aspect Ratio Mode (Handheld / Mobile / VR)" : "Aspect Ratio Mode (3440x1440 Ultrawide)");
        ImGui::PopFont();
        const char* aspectItems[] = { "16:9 Fit", "Stretch", handheldMode_ ? "Fill" : "21:9 Crop", "Custom" };
        int aspectIdx = static_cast<int>(config.video.aspectMode);
        if (fluentSegmentedControl("##aspect_seg", &aspectIdx, aspectItems, 4, 0.0f, segH, false)) {
            config.video.aspectMode = static_cast<AspectRatioMode>(aspectIdx);
            changed = true;
        }

        if (config.video.aspectMode == AspectRatioMode::CustomZoom) {
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("Custom Zoom Factor");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            if (fluentSliderFloat("##czoom", &config.video.customZoom, 1.0f, 1.4f, "%.2fx", sliderW)) {
                changed = true;
            }
        }

        drawHairlineDivider();
        toggleRow("##allow_tear", "Allow Tearing (VRR / Low-Latency)",
                  "Reduces compositor frame delay on VRR / Gamescope displays.",
                  &config.video.allowTearing);
        drawHairlineDivider();
        toggleRow("##vsync_en", "V-Sync",
                  "Locks presentation to display refresh rate.",
                  &config.video.vsync);
        drawHairlineDivider();
        toggleRow("##perf_hud", handheldMode_ ? "Show Performance HUD (View+RB)" : "Show Performance HUD (F9)",
                  "Displays live FPS, decode/render timing, bitrate, and sparkline.",
                  &config.showPerfHud);
    }
    endCard();
}

void UiManager::renderAudioSettingsCards(AppConfig& config, bool compact, bool& changed) {
    auto toggleRow = [&](const char* id, const char* title, const char* desc, bool* val) {
        const float startY = ImGui::GetCursorPosY();
        const float winPadR = ImGui::GetStyle().WindowPadding.x;
        const float textMaxX = std::max(140.0f, ImGui::GetWindowWidth() - winPadR - 72.0f);
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(textMaxX);
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        if (!compact && desc && *desc) {
            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "%s", desc);
            ImGui::PopFont();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        const float groupEndY = ImGui::GetCursorPosY();
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - winPadR - 48.0f,
                                   startY + (compact ? 0.0f : 6.0f * uiScale_)));
        if (fluentToggleSwitch(id, val)) {
            changed = true;
        }
        ImGui::SetCursorPosY(std::max(groupEndY, startY + (compact ? 30.0f : 44.0f * uiScale_)));
    };

    const bool stackSliders = compact || (ImGui::GetContentRegionAvail().x < 560.0f);

    // Card 1: Playback
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(compact ? 14.0f : 20.0f, compact ? 12.0f : 16.0f));
    ImGui::BeginChild("##card_audio_play", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        const float sliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(320.0f, ImGui::GetContentRegionAvail().x * 0.55f);
        ImGui::PushFont(fontSemibold_);
#ifdef _WIN32
        ImGui::TextColored(kColEmeraldHi, "WASAPI Playback");
#elif defined(__ANDROID__)
        ImGui::TextColored(kColEmeraldHi, "AAudio / Opus Playback");
#elif defined(__APPLE__)
        ImGui::TextColored(kColEmeraldHi, "CoreAudio / SDL2 Playback");
#else
        ImGui::TextColored(kColEmeraldHi, "PipeWire / SDL2 Audio Playback");
#endif
        ImGui::PopFont();
        drawHairlineDivider();

#ifdef _WIN32
        toggleRow("##aud_en", "Audio Playback Enabled", "48 kHz stereo Opus decoding via low-latency WASAPI.", &config.audio.enabled);
#elif defined(__ANDROID__)
        toggleRow("##aud_en", "Audio Playback Enabled", "48 kHz stereo Opus decoding via low-latency AAudio.", &config.audio.enabled);
#else
        toggleRow("##aud_en", "Audio Playback Enabled", "48 kHz stereo Opus decoding via low-latency PipeWire / SDL2.", &config.audio.enabled);
#endif
        drawHairlineDivider();

        const float startY = ImGui::GetCursorPosY();
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted("Master Volume");
        ImGui::PopFont();
        if (!stackSliders) {
            ImGui::SameLine();
            ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
        }
        int volPct = static_cast<int>(std::lround(std::clamp(config.audio.volume, 0.0f, 1.0f) * 100.0f));
        if (fluentSliderInt("##master_vol", &volPct, 0, 100, "%d%%", sliderW)) {
            config.audio.volume = static_cast<float>(volPct) / 100.0f;
            changed = true;
        }

#ifdef _WIN32
        drawHairlineDivider();
        toggleRow("##wasapi_excl", "WASAPI Exclusive Mode",
                  "Direct hardware buffer access for minimal audio delay (mutes other apps).",
                  &config.audio.exclusiveMode);
#endif
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // Card 2: Microphone Uplink
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(compact ? 14.0f : 20.0f, compact ? 12.0f : 16.0f));
    ImGui::BeginChild("##card_audio_mic", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        const float sliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(320.0f, ImGui::GetContentRegionAvail().x * 0.55f);
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColEmeraldHi, "Voice Chat Microphone");
        ImGui::PopFont();
        drawHairlineDivider();

        toggleRow("##mic_en", "Enable Microphone Uplink", "Streams Opus voice chat to your Xbox party/game.", &config.audio.micEnabled);
        if (config.audio.micEnabled) {
            drawHairlineDivider();
            toggleRow("##mic_mute", "Mute Microphone (F7)", "Temporarily silence outgoing mic audio.", &config.audio.micMuted);
            drawHairlineDivider();
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("Microphone Gain");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            if (fluentSliderFloat("##mic_gain", &config.audio.micGain, 0.1f, 3.0f, "%.2fx", sliderW)) {
                changed = true;
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void UiManager::renderInputSettingsCards(AppConfig& config, bool compact, bool& changed) {
    auto toggleRow = [&](const char* id, const char* title, const char* desc, bool* val) {
        const float startY = ImGui::GetCursorPosY();
        const float winPadR = ImGui::GetStyle().WindowPadding.x;
        const float textMaxX = std::max(140.0f, ImGui::GetWindowWidth() - winPadR - 72.0f);
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(textMaxX);
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        if (!compact && desc && *desc) {
            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "%s", desc);
            ImGui::PopFont();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        const float groupEndY = ImGui::GetCursorPosY();
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - winPadR - 48.0f,
                                   startY + (compact ? 0.0f : 6.0f * uiScale_)));
        if (fluentToggleSwitch(id, val)) {
            changed = true;
        }
        ImGui::SetCursorPosY(std::max(groupEndY, startY + (compact ? 30.0f : 44.0f * uiScale_)));
    };

    const bool stackSliders = compact || (ImGui::GetContentRegionAvail().x < 560.0f);

    auto sliderRow = [&](const char* id, const char* title, float* val, float mn, float mx, const char* fmt) {
        const float sliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(300.0f, ImGui::GetContentRegionAvail().x * 0.52f);
        const float startY = ImGui::GetCursorPosY();
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        if (!stackSliders) {
            ImGui::SameLine();
            ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
        }
        if (fluentSliderFloat(id, val, mn, mx, fmt, sliderW)) {
            changed = true;
        }
    };

    // Card 1: Gamepad Tuning & Haptics
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(compact ? 14.0f : 20.0f, compact ? 12.0f : 16.0f));
    ImGui::BeginChild("##card_gamepad", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColEmeraldHi, "Controller Deadzones & Haptics");
        ImGui::PopFont();
        drawHairlineDivider();

        sliderRow("##dz_l", "Left Stick Deadzone", &config.input.leftStickDeadzone, 0.0f, 0.35f, "%.2f");
        ImGui::Spacing();
        sliderRow("##dz_r", "Right Stick Deadzone", &config.input.rightStickDeadzone, 0.0f, 0.35f, "%.2f");
        ImGui::Spacing();
        sliderRow("##dz_t", "Trigger Deadzone", &config.input.triggerDeadzone, 0.0f, 0.25f, "%.2f");
        drawHairlineDivider();

        toggleRow("##rumble_en", "Controller Rumble", "Forward 4-motor Xbox vibration feedback to connected controllers.", &config.input.enableRumble);
#ifdef _WIN32
        drawHairlineDivider();
        toggleRow("##imp_trig", "Impulse Triggers (GameInput)", "Independent left & right trigger vibration on Xbox Series controllers.", &config.input.enableImpulseTriggers);
#endif
        drawHairlineDivider();
        toggleRow("##unord_in", "Unordered Low-Latency Input",
                  "Eliminates SCTP head-of-line blocking on rapid 125 Hz stick movements (applies on next stream).",
                  &config.input.unorderedInput);
        ImGui::Spacing();
        sliderRow("##rumble_str", "Rumble Strength", &config.input.rumbleStrength, 0.0f, 1.5f, "%.2fx");
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::Spacing();

#ifdef __ANDROID__
    // Card 2 (Android): Foldable Tabletop Mode & Multi-Touch Virtual Gamepad
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(compact ? 14.0f : 20.0f, compact ? 12.0f : 16.0f));
    ImGui::BeginChild("##card_fold_touch", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColEmeraldHi, "Foldable Tabletop & Touch Controls");
        ImGui::PopFont();
        drawHairlineDivider();

        ImGui::PushFont(fontSmall_);
        ImGui::TextColored(kColTextMuted, "Virtual Xbox Touch Gamepad");
        ImGui::PopFont();
        const char* touchModes[] = { "Auto", "Always On", "Off" };
        int tmIdx = std::clamp(static_cast<int>(config.input.touchControlsMode), 0, 2);
        if (fluentSegmentedControl("##touch_gp_mode", &tmIdx, touchModes, 3, 0.0f, 36.0f * uiScale_, true)) {
            config.input.touchControlsMode = static_cast<TouchControlsMode>(tmIdx);
            changed = true;
        }
        ImGui::Spacing();

        const float opSliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(300.0f, ImGui::GetContentRegionAvail().x * 0.52f);
        const float opY = ImGui::GetCursorPosY();
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted("Touch Overlay Opacity");
        ImGui::PopFont();
        if (!stackSliders) {
            ImGui::SameLine();
            ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - opSliderW, opY));
        }
        int opPct = static_cast<int>(std::lround(std::clamp(config.input.touchControlsOpacity, 0.20f, 0.90f) * 100.0f));
        if (fluentSliderInt("##touch_op", &opPct, 20, 90, "%d%%", opSliderW)) {
            config.input.touchControlsOpacity = static_cast<float>(opPct) / 100.0f;
            changed = true;
        }

        drawHairlineDivider();
        toggleRow("##touch_haptics", "Touch Button Haptics",
                  "Subtle tactile click vibration when pressing virtual Xbox controls.",
                  &config.input.touchControlsHaptics);
        drawHairlineDivider();
        toggleRow("##fold_tabletop", "Foldable Tabletop Split Mode",
                  "When half-folded horizontally (e.g. Pixel Fold), streams 16:9 video above the hinge and puts controls below.",
                  &config.enableFoldableTabletop);
        drawHairlineDivider();
        toggleRow("##fold_companion", "Companion Deck w/ Paired Controller",
                  "Shows live telemetry & 1-tap quick controls on the bottom half when a Bluetooth/USB controller is connected.",
                  &config.tabletopPreferCompanionWithGamepad);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::Spacing();
#endif

    if (!(compact && handheldMode_)) {
        // Card 2: Keyboard & Mouse
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(compact ? 14.0f : 20.0f, compact ? 12.0f : 16.0f));
        ImGui::BeginChild("##card_kbm", ImVec2(0.0f, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        {
            ImGui::PushFont(fontSemibold_);
            ImGui::TextColored(kColEmeraldHi, "Keyboard & Mouse");
            ImGui::PopFont();
            drawHairlineDivider();

            toggleRow("##kbm_virt", "KBM Virtual Xbox Gamepad", "Map WASD + Mouse look to a virtual Xbox controller.", &config.input.enableKbmVirtualGamepad);
            ImGui::Spacing();
            sliderRow("##mouse_sens", "Mouse Sensitivity", &config.input.mouseSensitivity, 0.2f, 3.0f, "%.2fx");
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }
}

void UiManager::renderUpdateBanner(UiViewState& viewState, const UiCallbacks& callbacks) {
    const UpdateStatus& st = viewState.updateStatus;
    if (st.dismissed) return;
    if (st.phase != UpdatePhase::Available &&
        st.phase != UpdatePhase::Downloading &&
        st.phase != UpdatePhase::Verifying &&
        st.phase != UpdatePhase::Applying &&
        st.phase != UpdatePhase::ReadyToRestart) {
        return;
    }

    const bool isBusy = (st.phase == UpdatePhase::Downloading ||
                         st.phase == UpdatePhase::Verifying ||
                         st.phase == UpdatePhase::Applying);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.06f, 0.16f, 0.12f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.133f, 0.820f, 0.392f, 0.45f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 12.0f));
    ImGui::BeginChild("##UpdateBanner", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        const float winW = ImGui::GetWindowWidth();
        const float availW = ImGui::GetContentRegionAvail().x;
        const bool narrowBanner = (winW < 620.0f);
        ImGui::PushFont(fontSemibold_);
        if (st.phase == UpdatePhase::Available) {
            ImGui::TextColored(kColEmeraldHi, "Update Available (%s)", st.available.shortCommit.c_str());
            if (!narrowBanner) {
                ImGui::SameLine(0.0f, 10.0f);
            }
            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "New build pushed to GitHub.");
            ImGui::PopFont();
        } else if (st.phase == UpdatePhase::ReadyToRestart) {
            ImGui::TextColored(kColEmeraldHi, "Update %s Verified & Ready", st.available.shortCommit.c_str());
        } else {
            ImGui::TextColored(kColEmeraldHi, "%s", st.statusText.empty() ? "Updating XcitedStream..." : st.statusText.c_str());
        }
        ImGui::PopFont();

        if (isBusy) {
            const float frac = (st.totalBytes > 0)
                                   ? std::clamp(static_cast<float>(st.downloadedBytes) / static_cast<float>(st.totalBytes), 0.0f, 1.0f)
                                   : 0.0f;
            const float barW = narrowBanner ? availW : std::max(120.0f, winW - 150.0f);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float barH = 8.0f;
            dl->AddRectFilled(p, ImVec2(p.x + barW, p.y + barH), toU32(kColSurface), 4.0f);
            if (frac > 0.0f) {
                dl->AddRectFilled(p, ImVec2(p.x + barW * frac, p.y + barH), toU32(kColEmeraldHi), 4.0f);
            } else {
                const float pulseX = static_cast<float>(std::fmod(monotonicNowSec() * 0.65, 1.0));
                const float segW = barW * 0.25f;
                const float x0 = p.x + pulseX * (barW - segW);
                dl->AddRectFilled(ImVec2(x0, p.y), ImVec2(x0 + segW, p.y + barH), toU32(kColEmeraldHi), 4.0f);
            }
            ImGui::Dummy(ImVec2(barW, barH));

            if (st.phase == UpdatePhase::Downloading) {
                if (!narrowBanner) {
                    ImGui::SameLine(winW - 114.0f);
                    ImGui::SetCursorPosY(16.0f);
                } else {
                    ImGui::Dummy(ImVec2(0.0f, 6.0f));
                }
                if (fluentSecondaryButton("Cancel", ImVec2(narrowBanner ? -1.0f : 96.0f, 32.0f), true)) {
                    if (callbacks.onCancelUpdate) callbacks.onCancelUpdate();
                }
            }
        } else {
            if (narrowBanner) {
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
                const float gap = 8.0f;
                const float laterW = 86.0f;
                const float updW = std::max(120.0f, availW - laterW - gap);
                if (fluentPrimaryButton(st.phase == UpdatePhase::ReadyToRestart ? "Restart Now" : "Update & Restart",
                                        ImVec2(updW, 34.0f), false)) {
                    if (callbacks.onInstallUpdate) callbacks.onInstallUpdate();
                }
                ImGui::SameLine(0.0f, gap);
                if (fluentSecondaryButton("Later", ImVec2(laterW, 34.0f), false)) {
                    viewState.updateStatus.dismissed = true;
                }
            } else {
                ImGui::SameLine(winW - 266.0f);
                ImGui::SetCursorPosY(11.0f);
                if (fluentPrimaryButton(st.phase == UpdatePhase::ReadyToRestart ? "Restart Now" : "Update & Restart",
                                        ImVec2(158.0f, 32.0f), false)) {
                    if (callbacks.onInstallUpdate) callbacks.onInstallUpdate();
                }
                ImGui::SameLine(0.0f, 8.0f);
                if (fluentSecondaryButton("Later", ImVec2(82.0f, 32.0f), false)) {
                    viewState.updateStatus.dismissed = true;
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    ImGui::Spacing();
}

void UiManager::renderCaptureAppSettingsCards(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks, bool compact, bool& changed) {
    auto toggleRow = [&](const char* id, const char* title, const char* desc, bool* val) {
        const float startY = ImGui::GetCursorPosY();
        const float winPadR = ImGui::GetStyle().WindowPadding.x;
        const float textMaxX = std::max(140.0f, ImGui::GetWindowWidth() - winPadR - 72.0f);
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(textMaxX);
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted(title);
        ImGui::PopFont();
        if (!compact && desc && *desc) {
            ImGui::PushFont(fontSmall_);
            ImGui::TextColored(kColTextMuted, "%s", desc);
            ImGui::PopFont();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        const float groupEndY = ImGui::GetCursorPosY();
        ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - winPadR - 48.0f,
                                   startY + (compact ? 0.0f : 6.0f * uiScale_)));
        if (fluentToggleSwitch(id, val)) {
            changed = true;
        }
        ImGui::SetCursorPosY(std::max(groupEndY, startY + (compact ? 30.0f : 44.0f * uiScale_)));
    };

    const bool stackSliders = compact || (ImGui::GetContentRegionAvail().x < 560.0f);

    // Card 1: Hardware Clip Recording & Screenshots
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(stackSliders ? 14.0f : 20.0f, 16.0f));
    ImGui::BeginChild("##card_cap", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        const float sliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(320.0f, ImGui::GetContentRegionAvail().x * 0.55f);
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColEmeraldHi, "Screenshots (F12) & Clip Recording (F10)");
        ImGui::PopFont();
        drawHairlineDivider();

        const float startY = ImGui::GetCursorPosY();
        ImGui::PushFont(fontSemibold_);
        ImGui::TextUnformatted("Recording Bitrate");
        ImGui::PopFont();
        if (!stackSliders) {
            ImGui::SameLine();
            ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
        }
        int recMbps = static_cast<int>(config.capture.recordBitrateMbps);
        if (fluentSliderInt("##rec_br", &recMbps, 5, 60, "%d Mbps", sliderW)) {
            config.capture.recordBitrateMbps = static_cast<uint32_t>(recMbps);
            changed = true;
        }

        drawHairlineDivider();
        toggleRow("##rec_aud", "Record Audio in MP4 Clips", "Mux AAC stereo stream audio into hardware-encoded MP4 clips.", &config.capture.recordAudio);
        drawHairlineDivider();

        if (fluentSecondaryButton("Open Captures Folder", ImVec2(stackSliders ? -1.0f : 190.0f, 36.0f))) {
            const std::string dir = config.capture.outputDir.empty()
                                        ? ConfigManager::getDefaultCaptureDir()
                                        : config.capture.outputDir;
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            openUrlOrPath(dir);
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // Card 2: Application Behavior & Hotkey Reference
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(stackSliders ? 14.0f : 20.0f, 16.0f));
    ImGui::BeginChild("##card_app", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColEmeraldHi, "Window & Tray Behavior");
        ImGui::PopFont();
        drawHairlineDivider();

#ifdef __ANDROID__
        {
            const float sliderW = stackSliders ? ImGui::GetContentRegionAvail().x : std::min(320.0f, ImGui::GetContentRegionAvail().x * 0.55f);
            const float startY = ImGui::GetCursorPosY();
            ImGui::PushFont(fontSemibold_);
            ImGui::TextUnformatted("Interface UI Scale");
            ImGui::PopFont();
            if (!stackSliders) {
                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - sliderW, startY));
            }
            int pct = static_cast<int>(std::lround(std::clamp(config.uiScaleMultiplier, 0.70f, 1.40f) * 100.0f));
            if (fluentSliderInt("##ui_scale_pct", &pct, 75, 135, "%d%%", sliderW)) {
                config.uiScaleMultiplier = static_cast<float>(pct) / 100.0f;
                changed = true;
            }
        }
        drawHairlineDivider();
#endif
        toggleRow("##auto_tune_startup", "Auto-Tune Optimal Settings on First Launch",
                  "Automatically probes your console, GPU, display & network on first run to apply optimal settings.",
                  &config.autoTuneOnStartup);
        drawHairlineDivider();
        toggleRow("##start_fs", "Start in Borderless Fullscreen", "Launch directly into full-screen mode.", &config.startFullscreen);
#ifdef _WIN32
        drawHairlineDivider();
        toggleRow("##min_tray", "Minimize to System Tray", "Keep XcitedStream accessible in the Windows notification tray.", &config.minimizeToTray);
#endif

        drawHairlineDivider();
        ImGui::PushFont(fontSmall_);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kColTextMuted, "Controller Menus: L1/R1 Main Tabs · L2/R2 Sub-Tabs · D-Pad </> Sliders · X Auto-Tune · Y Refresh · R-Stick Scroll");
        ImGui::TextColored(kColTextMuted, "Gamepad In-Stream Chords: View+Menu Overlay · View+LB Guide · View+RB Perf HUD · View+Y Capture");
        ImGui::TextColored(kColTextMuted, "Keyboard: F8 Overlay · F9 HUD · F10 Record · F11 Fullscreen · F12 Capture · Home Guide · F6 End");
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // Card 3: Automatic GitHub Updates
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(stackSliders ? 14.0f : 20.0f, 16.0f));
    ImGui::BeginChild("##card_updates", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        ImGui::PushFont(fontSemibold_);
        ImGui::TextColored(kColEmeraldHi, "Automatic Updates (GitHub)");
        ImGui::PopFont();

        if (!stackSliders) {
            ImGui::SameLine(0.0f, 12.0f);
        }
        char verPill[64]{};
        std::snprintf(verPill, sizeof(verPill), "v%s · %s",
                      AutoUpdater::currentVersion().c_str(), AutoUpdater::currentCommit().c_str());
        ImGui::PushFont(fontSmall_);
        drawPillBadge(verPill, kColSurface, kColInfo, &kColBorder);
        ImGui::PopFont();
        drawHairlineDivider();

        toggleRow("##upd_auto_chk", "Auto-Check on Startup & Every 15 Min",
                  "Checks GitHub Releases automatically whenever a new build is pushed.",
                  &config.updates.autoCheck);
        drawHairlineDivider();
        toggleRow("##upd_auto_inst", "Auto-Install & Restart When Idle",
                  "Downloads, SHA-256 verifies, and restarts automatically when not streaming.",
                  &config.updates.autoInstall);
        drawHairlineDivider();

        const UpdateStatus& st = viewState.updateStatus;
        const bool isBusy = (st.phase == UpdatePhase::Checking ||
                             st.phase == UpdatePhase::Downloading ||
                             st.phase == UpdatePhase::Verifying ||
                             st.phase == UpdatePhase::Applying);

        if (fluentSecondaryButton(isBusy ? "Checking..." : "Check for Updates", ImVec2(stackSliders ? -1.0f : 172.0f, 36.0f))) {
            if (!isBusy && callbacks.onCheckUpdates) {
                callbacks.onCheckUpdates();
            }
        }
        if (st.phase == UpdatePhase::Available || st.phase == UpdatePhase::ReadyToRestart) {
            if (!stackSliders) {
                ImGui::SameLine(0.0f, 10.0f);
            } else {
                ImGui::Dummy(ImVec2(0.0f, 6.0f));
            }
            if (fluentPrimaryButton("Update & Restart", ImVec2(stackSliders ? -1.0f : 164.0f, 36.0f), false)) {
                if (callbacks.onInstallUpdate) callbacks.onInstallUpdate();
            }
        }

        if (!stackSliders) {
            ImGui::SameLine(0.0f, 12.0f);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 7.0f);
        } else {
            ImGui::Dummy(ImVec2(0.0f, 4.0f));
        }
        ImGui::PushFont(fontSmall_);
        ImGui::PushTextWrapPos(0.0f);
        if (st.phase == UpdatePhase::Error && !st.errorText.empty()) {
            ImGui::TextColored(kColWarn, "%s", st.errorText.c_str());
        } else if (!st.statusText.empty()) {
            ImGui::TextColored(st.phase == UpdatePhase::UpToDate ? kColEmeraldHi : kColTextMuted, "%s", st.statusText.c_str());
        } else {
            ImGui::TextColored(kColTextMuted, "Repo: %s", config.updates.repo.c_str());
        }
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

// ============================================================================
// Embedded & Pop-Out Live Log Console (with Level Filter Pills)
// ============================================================================
void UiManager::renderLogsView(UiViewState& viewState, bool embedded) {
    auto drawLogBody = [&]() {
        const float logAvailW = ImGui::GetContentRegionAvail().x;
        const bool narrowLog = (logAvailW < 540.0f);
        const bool ultraNarrowLog = (logAvailW < 380.0f);
        const char* lvlLabelsWide[] = { "All", "Info+", "Warn+", "Errors" };
        const char* lvlLabelsCompact[] = { "All", "Info", "Warn", "Err" };
        const char** lvlLabels = ultraNarrowLog ? lvlLabelsCompact : lvlLabelsWide;
        const float barStartY = ImGui::GetCursorPosY();
        const float segH = 34.0f * uiScale_;
        const bool showBumpers = !narrowLog && (handheldMode_ || (viewState.connectedGamepads > 0));
        if (showBumpers) {
            ImGui::SetCursorPosY(barStartY + (segH - 26.0f * uiScale_) * 0.5f);
            drawBumperChip("L2", fontSmall_);
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::SetCursorPosY(barStartY);
        }
        const float clearW = (ultraNarrowLog ? 62.0f : (narrowLog ? 74.0f : 92.0f)) * uiScale_;
        const float segW = narrowLog ? std::max(180.0f, logAvailW - clearW - 8.0f) : (300.0f * uiScale_);
        ImGui::PushFont(fontSmall_);
        fluentSegmentedControl("##log_lvl", &logFilterLevel_, lvlLabels, 4, segW, segH, false);
        ImGui::PopFont();
        if (showBumpers) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::SetCursorPosY(barStartY + (segH - 26.0f * uiScale_) * 0.5f);
            drawBumperChip("R2", fontSmall_);
        }

        if (narrowLog) {
            ImGui::SameLine(0.0f, 8.0f);
        } else {
            ImGui::SameLine(std::max(420.0f * uiScale_, ImGui::GetWindowWidth() - clearW - ImGui::GetStyle().WindowPadding.x));
        }
        ImGui::SetCursorPosY(barStartY);
        if (fluentSecondaryButton("Clear", ImVec2(clearW, segH))) {
            Logger::instance().clear();
        }
        ImGui::SetCursorPosY(barStartY + segH + 8.0f);

        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColSurface);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * uiScale_, 12.0f * uiScale_));
        ImGui::BeginChild("##LogScroll", ImVec2(0.0f, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_HorizontalScrollbar);
        applyRightStickScroll();
        {
            ImGui::PushFont(fontMono_);
            const auto entries = Logger::instance().getRecentEntries(400);
            for (const auto& e : entries) {
                if (logFilterLevel_ == 1 && e.level == LogLevel::Debug) continue;
                if (logFilterLevel_ == 2 && (e.level == LogLevel::Debug || e.level == LogLevel::Info)) continue;
                if (logFilterLevel_ == 3 && e.level != LogLevel::Error) continue;

                ImVec4 col = kColTextPrimary;
                const char* lvl = "INFO";
                switch (e.level) {
                    case LogLevel::Debug: col = kColTextSubtle; lvl = "DBG "; break;
                    case LogLevel::Info:  col = ImVec4(0.82f, 0.94f, 0.86f, 1.0f); lvl = "INFO"; break;
                    case LogLevel::Warn:  col = kColWarn; lvl = "WARN"; break;
                    case LogLevel::Error: col = kColDanger; lvl = "ERR "; break;
                }
                ImGui::TextColored(col, "[%s] [%s] [%s] %s",
                                   e.timestamp.c_str(), lvl, e.category.c_str(), e.message.c_str());
            }
            if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 12.0f) {
                ImGui::SetScrollHereY(1.0f);
            }
            ImGui::PopFont();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    };

    if (embedded) {
        ImGui::PushFont(fontTitle_);
        ImGui::TextUnformatted("Diagnostics & Logs");
        ImGui::PopFont();
        ImGui::PushFont(fontSmall_);
        ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
#ifdef _WIN32
        ImGui::TextWrapped("Real-time WebRTC, Media Foundation NVDEC, D3D11, and WASAPI telemetry.");
#elif defined(__ANDROID__)
        ImGui::TextWrapped("Real-time WebRTC, MediaCodec HW decode, OpenGL ES 3.0, and AAudio telemetry.");
#elif defined(__APPLE__)
        ImGui::TextWrapped("Real-time WebRTC, VideoToolbox, Metal/OpenGL, and CoreAudio telemetry.");
#else
        ImGui::TextWrapped("Real-time WebRTC, VA-API / V4L2 decode, OpenGL, and PipeWire telemetry.");
#endif
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 10.0f));
        drawLogBody();
    } else {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowSize(ImVec2(std::min(780.0f, vp->Size.x - 24.0f), std::min(340.0f, vp->Size.y * 0.65f)), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowBgAlpha(0.95f);
        if (ImGui::Begin("XcitedStream Diagnostics", &viewState.showLogWindow)) {
            drawLogBody();
        }
        ImGui::End();
    }
}

// ============================================================================
// In-Stream Top-Left Glass Pill Perf HUD (F9) with Live Sparkline
// ============================================================================
void UiManager::renderPerfHud(const AppConfig& /*config*/, const UiViewState& viewState) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const bool narrowHud = (vp->Size.x < 620.0f);
#ifdef __ANDROID__
    ImGui::SetNextWindowPos(ImVec2(14.0f, 34.0f), ImGuiCond_Always);
#else
    ImGui::SetNextWindowPos(ImVec2(16.0f, 16.0f), ImGuiCond_Always);
#endif
    ImGui::SetNextWindowBgAlpha(0.80f);

    constexpr ImGuiWindowFlags kHudFlags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoInputs;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.047f, 0.063f, 0.082f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(narrowHud ? 10.0f : 14.0f, 8.0f));

    if (ImGui::Begin("##PerfHud", nullptr, kHudFlags)) {
        const auto& s = viewState.stats;

        // Top Row: FPS + Res + Bitrate + Hardware Pills + Live Sparkline
        ImGui::PushFont(fontMono_);
        ImGui::TextColored(kColEmeraldHi, "%.1f FPS", s.fps);
        ImGui::SameLine(0.0f, narrowHud ? 8.0f : 10.0f);
        ImGui::TextColored(kColTextPrimary, "%ux%u", s.videoWidth, s.videoHeight);
        ImGui::SameLine(0.0f, narrowHud ? 8.0f : 10.0f);
        ImGui::TextColored(kColInfo, "%.1f Mbps", s.bitrateMbps);
        ImGui::PopFont();

        ImGui::PushFont(fontSmall_);
        ImGui::SameLine(0.0f, narrowHud ? 6.0f : 10.0f);
#ifdef _WIN32
        const char* defaultHwLabel = s.hardwareDecodeActive ? "NVDEC" : "SW";
#elif defined(__ANDROID__)
        const char* defaultHwLabel = s.hardwareDecodeActive ? "MEDIACODEC" : "SW";
#elif defined(__APPLE__)
        const char* defaultHwLabel = s.hardwareDecodeActive ? "VTB" : "SW";
#elif defined(__aarch64__) || defined(__arm64__)
        const char* defaultHwLabel = s.hardwareDecodeActive ? "IRIS V4L2" : "SW";
#else
        const char* defaultHwLabel = s.hardwareDecodeActive ? "VA-API" : "SW";
#endif
        const char* hwDecLabel = !s.hardwareDecoderName.empty() ? s.hardwareDecoderName.c_str() : defaultHwLabel;
        drawPillBadge(hwDecLabel,
                      s.hardwareDecodeActive ? ImVec4(0.086f, 0.639f, 0.290f, 0.25f) : ImVec4(0.60f, 0.36f, 0.08f, 0.35f),
                      s.hardwareDecodeActive ? kColEmeraldHi : kColWarn);

        if (s.tearingEnabled && !narrowHud) {
            ImGui::SameLine(0.0f, 5.0f);
            drawPillBadge("VRR", ImVec4(0.22f, 0.74f, 0.97f, 0.18f), kColInfo);
        }
        if (s.rtxVsrActive) {
            ImGui::SameLine(0.0f, 5.0f);
            drawPillBadge("RTX VSR", ImVec4(0.086f, 0.639f, 0.290f, 0.28f), kColEmeraldHi);
        }
        if (s.nacksSent > 0 && !narrowHud) {
            ImGui::SameLine(0.0f, 5.0f);
            char nackLabel[32];
            std::snprintf(nackLabel, sizeof(nackLabel), "NACK %llu/%llu",
                          static_cast<unsigned long long>(s.packetsRecovered),
                          static_cast<unsigned long long>(s.nacksSent));
            drawPillBadge(nackLabel, ImVec4(0.961f, 0.698f, 0.212f, 0.16f), kColWarn);
        }
        if (viewState.isRecording) {
            ImGui::SameLine(0.0f, 5.0f);
            char recLabel[32];
            std::snprintf(recLabel, sizeof(recLabel), "REC %.0fs", viewState.recordingDurationSec);
            drawPillBadge(recLabel, ImVec4(0.86f, 0.20f, 0.20f, 0.85f), kColTextPrimary);
        }

        // Live 60-sample mini bitrate/stability sparkline on the right (skip on narrow portrait cover screen)
        if (!narrowHud) {
            ImGui::SameLine(0.0f, 12.0f);
            const float spW = 74.0f;
            const float spH = 20.0f;
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(spW, spH));
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p0, ImVec2(p0.x + spW, p0.y + spH), ImGui::GetColorU32(ImVec4(1, 1, 1, 0.04f)), 4.0f);

            if (historyCount_ >= 2) {
                float maxVal = 10.0f;
                for (size_t k = 0; k < historyCount_; ++k) {
                    const size_t idx = (historyHead_ + kSparklineSamples - historyCount_ + k) % kSparklineSamples;
                    maxVal = std::max(maxVal, bitrateHistory_[idx]);
                }
                ImVec2 pts[kSparklineSamples];
                for (size_t k = 0; k < historyCount_; ++k) {
                    const size_t idx = (historyHead_ + kSparklineSamples - historyCount_ + k) % kSparklineSamples;
                    const float x = p0.x + 2.0f + (spW - 4.0f) * (static_cast<float>(k) / static_cast<float>(historyCount_ - 1));
                    const float norm = std::clamp(bitrateHistory_[idx] / maxVal, 0.0f, 1.0f);
                    const float y = p0.y + spH - 2.0f - norm * (spH - 5.0f);
                    pts[k] = ImVec2(x, y);
                }
                // Subtle translucent emerald bars underneath
                for (size_t k = 0; k < historyCount_; ++k) {
                    dl->AddLine(ImVec2(pts[k].x, p0.y + spH - 2.0f), pts[k],
                                ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, 0.18f)), 1.2f);
                }
                dl->AddPolyline(pts, static_cast<int>(historyCount_), toU32(kColEmeraldHi), 0, 1.5f);
            }
        }
        ImGui::PopFont();

        // Bottom Telemetry Row
        ImGui::PushFont(fontMono_);
        if (narrowHud) {
            ImGui::TextColored(kColTextMuted,
                               "DEC %.1fms · RTT %.0fms · JIT %.1fms · LOSS %.1f%%",
                               s.decodeTimeMs, s.rttMs, s.jitterMs, s.packetLossPct);
        } else {
            ImGui::TextColored(kColTextMuted,
                               handheldMode_
                                   ? "DEC %.2fms  ·  REN %.2fms  ·  RTT %.1fms  ·  JIT %.1fms  ·  LOSS %.2f%%   [View+Menu Overlay]"
                                   : "DEC %.2fms  ·  REN %.2fms  ·  RTT %.1fms  ·  JIT %.1fms  ·  LOSS %.2f%%   [F8 Menu]",
                               s.decodeTimeMs, s.renderTimeMs, s.rttMs, s.jitterMs, s.packetLossPct);
        }
        ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// ============================================================================
// Animated Glass Slide-Over In-Stream Drawer (F8 / View+Menu)
// ============================================================================
void UiManager::renderInStreamDrawer(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const bool useHandheldDrawer = handheldMode_ || (vp->Size.x <= 1360.0f && viewState.connectedGamepads > 0);
    const int tabCount = useHandheldDrawer ? 4 : 3;
    activeDrawerTab_ = std::clamp(activeDrawerTab_, 0, tabCount - 1);

    // Controller shortcuts inside the in-stream drawer: L1/R1 switch tabs, B closes drawer/logs
    if (viewState.showInStreamDrawer && !ImGui::IsAnyItemActive()) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) {
            activeDrawerTab_ = (activeDrawerTab_ + tabCount - 1) % tabCount;
            focusDrawerNextFrame_ = true;
        } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) {
            activeDrawerTab_ = (activeDrawerTab_ + 1) % tabCount;
            focusDrawerNextFrame_ = true;
        } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
            if (viewState.showLogWindow) {
                viewState.showLogWindow = false;
            } else {
                viewState.showInStreamDrawer = false;
            }
        }
    }

    // Subtle frosted scrim over game stream while drawer is open
    ImDrawList* bgDl = ImGui::GetBackgroundDrawList();
    bgDl->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y),
                        ImGui::GetColorU32(ImVec4(0.015f, 0.024f, 0.035f, 0.44f * drawerAnim_)));

    const float desiredDrawerW = useHandheldDrawer
                                     ? std::clamp(vp->Size.x * 0.48f, 440.0f, 700.0f)
                                     : std::clamp(vp->Size.x * 0.32f, 390.0f, 450.0f);
    const float drawerW = std::min(vp->Size.x * 0.94f, desiredDrawerW);
    const float slideOffset = (1.0f - drawerAnim_) * (drawerW + 24.0f);

    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x - drawerW + slideOffset, vp->Pos.y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(drawerW, vp->Size.y), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.95f * drawerAnim_);
    if (focusDrawerNextFrame_) {
        ImGui::SetNextWindowFocus();
    }

    constexpr ImGuiWindowFlags kDrawerFlags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.055f, 0.071f, 0.094f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * uiScale_, 14.0f * uiScale_));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, drawerAnim_);

    if (ImGui::Begin("##InStreamDrawer", nullptr, kDrawerFlags)) {
#ifdef __ANDROID__
        ImGui::Dummy(ImVec2(0.0f, 20.0f));
#endif
        const float headerY = ImGui::GetCursorPosY();
        // Branded Header
        if (void* texId = logoImGuiTextureId()) {
            ImGui::Image(reinterpret_cast<ImTextureID>(texId), ImVec2(26.0f * uiScale_, 26.0f * uiScale_));
            ImGui::SameLine(0.0f, 10.0f);
        }
        ImGui::SetCursorPosY(headerY + 2.0f);
        ImGui::PushFont(fontHeading_);
        ImGui::TextUnformatted("Stream Controls");
        ImGui::PopFont();

        const float closeW = 110.0f * uiScale_;
        ImGui::SameLine(ImGui::GetWindowWidth() - closeW - 18.0f * uiScale_);
        ImGui::SetCursorPosY(headerY - 2.0f);
        if (fluentSecondaryButton(useHandheldDrawer ? "Resume (B)" : "Close F8", ImVec2(closeW, 36.0f * uiScale_))) {
            viewState.showInStreamDrawer = false;
        }

        drawHairlineDivider();

#ifdef __ANDROID__
        const bool showDrawerBumpers = (viewState.connectedGamepads > 0) && (drawerW >= 400.0f);
#else
        const bool showDrawerBumpers = useHandheldDrawer || (viewState.connectedGamepads > 0);
#endif
        const float drawerFooterH = showDrawerBumpers ? (42.0f * uiScale_) : 0.0f;

        if (useHandheldDrawer) {
            // Quick Access 4-Tab Layout: Quick | Video | Audio | Input
            const char* handheldTabs[] = { "Quick", "Video", "Audio", "Input" };
            const float tabH = 40.0f * uiScale_;
            const float availW = ImGui::GetContentRegionAvail().x;
            const bool showTabBumpers = (availW >= 420.0f);
            const float segW = showTabBumpers ? std::max(220.0f, availW - 108.0f * uiScale_) : availW;
            const float startY = ImGui::GetCursorPosY();
            if (showTabBumpers) {
                ImGui::SetCursorPosY(startY + (tabH - 28.0f * uiScale_) * 0.5f);
                drawBumperChip("L1", fontSmall_);
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::SetCursorPosY(startY);
            }
            ImGui::PushFont(fontSemibold_);
            if (fluentSegmentedControl("##drawer_tabs_hh", &activeDrawerTab_, handheldTabs, 4, segW, tabH, true)) {
                focusDrawerNextFrame_ = true;
            }
            ImGui::PopFont();
            if (showTabBumpers) {
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::SetCursorPosY(startY + (tabH - 28.0f * uiScale_) * 0.5f);
                drawBumperChip("R1", fontSmall_);
            }
            ImGui::SetCursorPosY(startY + tabH + 10.0f);

            bool changed = false;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
            ImGui::BeginChild("##DrawerSettingsScroll", ImVec2(0.0f, -drawerFooterH), ImGuiChildFlags_None);
            applyRightStickScroll();
            {
                if (activeDrawerTab_ == 0) {
                    // Tab 0: Spacious 3x2 Quick Action Grid (large touch & controller targets)
                    const float gap = 10.0f * uiScale_;
                    const float tileW = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
                    const float tileH = 92.0f * uiScale_;

                    if (focusDrawerNextFrame_) {
                        ImGui::SetKeyboardFocusHere();
                        focusDrawerNextFrame_ = false;
                    }
                    if (fluentQuickTile("##qa_guide", drawIconGuide, "Xbox Guide", "View+LB",
                                        ImVec2(tileW, tileH), true, false, fontSmall_)) {
                        if (callbacks.onSendGuideButton) callbacks.onSendGuideButton();
                    }
                    ImGui::SameLine(0.0f, gap);
                    if (fluentQuickTile("##qa_hud", drawIconHud, "Perf HUD", "View+RB",
                                        ImVec2(tileW, tileH), config.showPerfHud, false, fontSmall_)) {
                        config.showPerfHud = !config.showPerfHud;
                        changed = true;
                    }
                    ImGui::SameLine(0.0f, gap);
                    if (fluentQuickTile("##qa_disc", drawIconPower, "End Stream", "Disconnect",
                                        ImVec2(tileW, tileH), false, true, fontSmall_)) {
                        viewState.showInStreamDrawer = false;
                        if (callbacks.onDisconnect) callbacks.onDisconnect();
                    }

                    ImGui::Dummy(ImVec2(0.0f, 4.0f));
                    if (fluentQuickTile("##qa_kf", drawIconKeyframe, "Keyframe", "View+X",
                                        ImVec2(tileW, tileH), false, false, fontSmall_)) {
                        if (callbacks.onRequestKeyframe) callbacks.onRequestKeyframe();
                    }
                    ImGui::SameLine(0.0f, gap);
                    if (fluentQuickTile("##qa_shot", drawIconCamera, "Screenshot", "View+Y",
                                        ImVec2(tileW, tileH), false, false, fontSmall_)) {
                        if (callbacks.onTakeScreenshot) callbacks.onTakeScreenshot();
                    }
                    ImGui::SameLine(0.0f, gap);
                    if (fluentQuickTile("##qa_mic", drawIconMic, config.audio.micMuted ? "Unmute Mic" : "Mute Mic",
                                        config.audio.micEnabled ? "Active" : "Mic Off",
                                        ImVec2(tileW, tileH), !config.audio.micMuted && config.audio.micEnabled, false, fontSmall_)) {
                        if (!config.audio.micEnabled) {
                            config.audio.micEnabled = true;
                            config.audio.micMuted = false;
                        } else {
                            config.audio.micMuted = !config.audio.micMuted;
                        }
                        changed = true;
                    }

                    ImGui::Dummy(ImVec2(0.0f, 10.0f * uiScale_));

                    // Live Stream Health Telemetry Summary Card
                    const auto& s = viewState.stats;
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * uiScale_, 12.0f * uiScale_));
                    ImGui::BeginChild("##DrawerTelemetryCard", ImVec2(0.0f, 0.0f),
                                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
                    {
                        ImGui::PushFont(fontSemibold_);
                        ImGui::TextColored(kColEmeraldHi, "Live Stream Health");
                        ImGui::PopFont();
                        ImGui::SameLine(0.0f, 10.0f);
                        ImGui::PushFont(fontSmall_);
#ifdef __ANDROID__
                        const char* defaultDrawerHwBadge = s.hardwareDecodeActive ? "MediaCodec HW" : "SW Decode";
#elif defined(__APPLE__)
                        const char* defaultDrawerHwBadge = s.hardwareDecodeActive ? "VideoToolbox HW" : "SW Decode";
#elif defined(__aarch64__) || defined(__arm64__)
                        const char* defaultDrawerHwBadge = s.hardwareDecodeActive ? "IRIS V4L2 HW" : "SW Decode";
#else
                        const char* defaultDrawerHwBadge = s.hardwareDecodeActive ? "VA-API HW" : "SW Decode";
#endif
                        const char* drawerHwBadge = !s.hardwareDecoderName.empty() ? s.hardwareDecoderName.c_str() : defaultDrawerHwBadge;
                        drawPillBadge(drawerHwBadge,
                                      s.hardwareDecodeActive ? kColEmeraldTint : ImVec4(0.60f, 0.36f, 0.08f, 0.30f),
                                      s.hardwareDecodeActive ? kColEmeraldHi : kColWarn);
                        ImGui::PopFont();
                        drawHairlineDivider();
                        ImGui::PushFont(fontMono_);
                        ImGui::TextColored(kColTextPrimary, "%.1f FPS  ·  %ux%u  ·  %.1f Mbps",
                                           s.fps, s.videoWidth, s.videoHeight, s.bitrateMbps);
                        ImGui::TextColored(kColTextMuted, "DEC %.2fms  ·  REN %.2fms  ·  RTT %.1fms",
                                           s.decodeTimeMs, s.renderTimeMs, s.rttMs);
                        ImGui::TextColored(kColTextMuted, "JITTER %.1fms  ·  LOSS %.2f%%  ·  NACK %llu",
                                           s.jitterMs, s.packetLossPct, static_cast<unsigned long long>(s.nacksSent));
                        ImGui::PopFont();
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
                    ImGui::PopStyleColor();

                    ImGui::Dummy(ImVec2(0.0f, 8.0f * uiScale_));
                    if (fluentSecondaryButton(viewState.showLogWindow ? "Hide Diagnostics Log" : "Show Diagnostics Log",
                                              ImVec2(-1.0f, 40.0f * uiScale_))) {
                        viewState.showLogWindow = !viewState.showLogWindow;
                    }
                    ImGui::Dummy(ImVec2(0.0f, 6.0f * uiScale_));
                    if (fluentSecondaryButton("Disconnect & Return to Consoles",
                                              ImVec2(-1.0f, 44.0f * uiScale_), true)) {
                        viewState.showInStreamDrawer = false;
                        if (callbacks.onDisconnect) callbacks.onDisconnect();
                    }
                } else {
                    if (focusDrawerNextFrame_) {
                        ImGui::SetKeyboardFocusHere();
                        focusDrawerNextFrame_ = false;
                    }
                    switch (activeDrawerTab_) {
                        case 1: renderVideoSettingsCards(config, true, changed); break;
                        case 2: renderAudioSettingsCards(config, true, changed); break;
                        case 3: renderInputSettingsCards(config, true, changed); break;
                    }
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();

            if (changed && callbacks.onConfigChanged) {
                callbacks.onConfigChanged();
            }
        } else {
            // Desktop Layout: 4x2 Quick Action Grid + Video/Audio/Input Tuning Tabs
            const float gap = 8.0f;
            const float tileW = (ImGui::GetContentRegionAvail().x - gap * 3.0f) / 4.0f;
            const float tileH = 74.0f;

            if (focusDrawerNextFrame_) {
                ImGui::SetKeyboardFocusHere();
                focusDrawerNextFrame_ = false;
            }
            if (fluentQuickTile("##qa_guide", drawIconGuide, "Guide", "Home", ImVec2(tileW, tileH), true, false, fontSmall_)) {
                if (callbacks.onSendGuideButton) callbacks.onSendGuideButton();
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentQuickTile("##qa_kf", drawIconKeyframe, "Keyframe", "IDR", ImVec2(tileW, tileH), false, false, fontSmall_)) {
                if (callbacks.onRequestKeyframe) callbacks.onRequestKeyframe();
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentQuickTile("##qa_shot", drawIconCamera, "Capture", "F12", ImVec2(tileW, tileH), false, false, fontSmall_)) {
                if (callbacks.onTakeScreenshot) callbacks.onTakeScreenshot();
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentQuickTile("##qa_rec", drawIconRecord, viewState.isRecording ? "Stop Rec" : "Record", "F10",
                                ImVec2(tileW, tileH), false, viewState.isRecording, fontSmall_)) {
                if (callbacks.onToggleRecording) callbacks.onToggleRecording();
            }

            if (fluentQuickTile("##qa_fs", drawIconFullscreen, "Fullscr", "F11", ImVec2(tileW, tileH), false, false, fontSmall_)) {
                if (callbacks.onToggleFullscreen) callbacks.onToggleFullscreen();
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentQuickTile("##qa_mic", drawIconMic, config.audio.micMuted ? "Unmute" : "Mic Mute", "F7",
                                ImVec2(tileW, tileH), !config.audio.micMuted && config.audio.micEnabled, false, fontSmall_)) {
                config.audio.micMuted = !config.audio.micMuted;
                if (callbacks.onConfigChanged) callbacks.onConfigChanged();
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentQuickTile("##qa_hud", drawIconHud, "Perf HUD", "F9",
                                ImVec2(tileW, tileH), config.showPerfHud, false, fontSmall_)) {
                config.showPerfHud = !config.showPerfHud;
                if (callbacks.onConfigChanged) callbacks.onConfigChanged();
            }
            ImGui::SameLine(0.0f, gap);
            if (fluentQuickTile("##qa_disc", drawIconPower, "End", "F6",
                                ImVec2(tileW, tileH), false, true, fontSmall_)) {
                viewState.showInStreamDrawer = false;
                if (callbacks.onDisconnect) callbacks.onDisconnect();
            }

            ImGui::Spacing();
            if (fluentSecondaryButton(viewState.showLogWindow ? "Hide Diagnostics Window" : "Open Diagnostics Window",
                                      ImVec2(-1.0f, 30.0f))) {
                viewState.showLogWindow = !viewState.showLogWindow;
            }

            drawHairlineDivider();

            const char* drawerTabs[] = { "Video", "Audio", "Input" };
            const float tabH = 34.0f;
            if (showDrawerBumpers) {
                const float availW = ImGui::GetContentRegionAvail().x;
                const float segW = std::max(180.0f, availW - 104.0f);
                const float startY = ImGui::GetCursorPosY();
                ImGui::SetCursorPosY(startY + 4.0f);
                drawBumperChip("L1", fontSmall_);
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::SetCursorPosY(startY);
                ImGui::PushFont(fontSemibold_);
                fluentSegmentedControl("##drawer_tabs", &activeDrawerTab_, drawerTabs, 3, segW, tabH, true);
                ImGui::PopFont();
                ImGui::SameLine(0.0f, 6.0f);
                ImGui::SetCursorPosY(startY + 4.0f);
                drawBumperChip("R1", fontSmall_);
                ImGui::SetCursorPosY(startY + tabH + 8.0f);
            } else {
                ImGui::PushFont(fontSemibold_);
                fluentSegmentedControl("##drawer_tabs", &activeDrawerTab_, drawerTabs, 3, 0.0f, tabH, true);
                ImGui::PopFont();
            }

            bool changed = false;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
            ImGui::BeginChild("##DrawerSettingsScroll", ImVec2(0.0f, -drawerFooterH), ImGuiChildFlags_None);
            applyRightStickScroll();
            {
                switch (activeDrawerTab_) {
                    case 0: renderVideoSettingsCards(config, true, changed); break;
                    case 1: renderAudioSettingsCards(config, true, changed); break;
                    case 2: renderInputSettingsCards(config, true, changed); break;
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();

            if (changed && callbacks.onConfigChanged) {
                callbacks.onConfigChanged();
            }
        }

        // Crisp Controller Button Helper Footer inside the Drawer
        if (showDrawerBumpers) {
            drawHairlineDivider();
            const ImVec4 colA(0.086f, 0.58f, 0.27f, 1.0f);
            const ImVec4 colB(0.75f, 0.21f, 0.22f, 1.0f);
            const ImVec4 colNeutral(0.18f, 0.22f, 0.29f, 1.0f);

            drawControllerHintItem("A", (useHandheldDrawer && activeDrawerTab_ == 0) ? "Run" : "Toggle",
                                   colA, kColTextPrimary, fontSmall_);
            ImGui::SameLine(0.0f, 12.0f * uiScale_);
            if (!(useHandheldDrawer && activeDrawerTab_ == 0)) {
                drawControllerHintItem("</>", "Slider", colNeutral, kColTextPrimary, fontSmall_);
                ImGui::SameLine(0.0f, 12.0f * uiScale_);
            }
            drawControllerHintItem("L1/R1", "Tab", colNeutral, kColTextPrimary, fontSmall_);
            ImGui::SameLine(0.0f, 12.0f * uiScale_);
            drawControllerHintItem("B", "Resume", colB, kColTextPrimary, fontSmall_);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

// ============================================================================
// Floating Glass Toast Pill (Clickable to Dismiss + Close Button)
// ============================================================================
void UiManager::renderToast(UiViewState& viewState) {
    if (viewState.toastMessage.empty()) return;
    const double now = monotonicNowSec();
    const double remaining = viewState.toastExpireTimeSec - now;
    if (remaining <= 0.0) {
        viewState.toastMessage.clear();
        viewState.toastExpireTimeSec = 0.0;
        return;
    }

    const float alpha = static_cast<float>(std::clamp(remaining / 0.45, 0.0, 1.0));
    const ImGuiViewport* vp = ImGui::GetMainViewport();

    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + vp->Size.y - 48.0f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.94f * alpha);

    constexpr ImGuiWindowFlags kToastFlags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.075f, 0.098f, 0.125f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.133f, 0.820f, 0.392f, 0.45f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 20.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 9.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);

    bool dismiss = false;
    if (ImGui::Begin("##ToastPill", nullptr, kToastFlags)) {
        ImGui::PushFont(fontSemibold_);
        ImGui::PushTextWrapPos(std::max(200.0f, vp->Size.x - 84.0f));
        ImGui::TextColored(kColEmeraldHi, "%s", viewState.toastMessage.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopFont();

        ImGui::SameLine(0.0f, 14.0f);
        // Clean circular close (x) button
        const ImVec2 btnPos = ImGui::GetCursorScreenPos();
        const float btnSz = 20.0f;
        if (ImGui::InvisibleButton("##ToastClose", ImVec2(btnSz, btnSz))) {
            dismiss = true;
        }
        const bool btnHovered = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 c(btnPos.x + btnSz * 0.5f, btnPos.y + btnSz * 0.5f);
        if (btnHovered) {
            dl->AddCircleFilled(c, btnSz * 0.5f, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.16f)), 16);
        }
        const float xR = 4.2f;
        const ImU32 xCol = toU32(btnHovered ? kColTextPrimary : kColTextMuted);
        dl->AddLine(ImVec2(c.x - xR, c.y - xR), ImVec2(c.x + xR, c.y + xR), xCol, 1.6f);
        dl->AddLine(ImVec2(c.x + xR, c.y - xR), ImVec2(c.x - xR, c.y + xR), xCol, 1.6f);

        // Clicking anywhere on the toast pill also dismisses it immediately
        if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            dismiss = true;
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);

    if (dismiss) {
        viewState.toastMessage.clear();
        viewState.toastExpireTimeSec = 0.0;
    }
}

#ifdef __ANDROID__
// ============================================================================
// Android Foldable Tabletop Split Deck & Multi-Touch Virtual Xbox Controller
// ============================================================================
void UiManager::renderAndroidInStreamOverlays(AppConfig& config, UiViewState& viewState, const UiCallbacks& callbacks) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float invScale = (androidLogicalScale_ > 0.1f) ? (1.0f / androidLogicalScale_) : 1.0f;

    const bool isTabletop =
        config.enableFoldableTabletop &&
        viewState.foldState.posture == FoldPosture::Tabletop &&
        viewState.foldState.hingeTop >= 120 &&
        viewState.foldState.hingeBottom < static_cast<int>(androidViewportH_) - 120;

    if (isTabletop) {
        const float deckTopY = static_cast<float>(viewState.foldState.hingeBottom) * invScale;
        renderFoldableTabletopDeck(config, viewState, callbacks, deckTopY);
        return;
    }

    // Flat phone / unfolded 8" tablet mode
    const bool showTouchPad =
        !viewState.showInStreamDrawer &&
        (config.input.touchControlsMode == TouchControlsMode::AlwaysOn ||
         (config.input.touchControlsMode == TouchControlsMode::Auto && viewState.connectedGamepads == 0));

    if (showTouchPad) {
        renderAndroidTouchGamepad(config, viewState, callbacks, 0.0f, vp->Size.y, false);
    } else {
        viewState.virtualGamepadActive = false;
        viewState.virtualGamepadState = GamepadState{};
        leftStickPointerId_ = -1;
        rightStickPointerId_ = -1;
        prevVirtualButtonMask_ = 0;

        // Subtle top-center floating menu pill so touch users can always summon Stream Controls
        if (!viewState.showInStreamDrawer) {
            ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + 30.0f),
                                    ImGuiCond_Always, ImVec2(0.5f, 0.0f));
            ImGui::SetNextWindowBgAlpha(0.58f);
            constexpr ImGuiWindowFlags kPillFlags =
                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.055f, 0.075f, 0.102f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.14f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 4.0f));
            if (ImGui::Begin("##FloatingOverlayPill", nullptr, kPillFlags)) {
                ImGui::PushFont(fontSmall_);
                if (fluentSecondaryButton("Controls", ImVec2(82.0f, 26.0f))) {
                    viewState.showInStreamDrawer = true;
                }
                ImGui::PopFont();
            }
            ImGui::End();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor(2);
        }
    }
}

void UiManager::renderFoldableTabletopDeck(AppConfig& config,
                                           UiViewState& viewState,
                                           const UiCallbacks& callbacks,
                                           float deckTopY) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float deckH = std::max(140.0f, vp->Size.y - deckTopY);

    // Choose default lower-half experience:
    //  - No physical controller paired -> Dedicated Virtual Xbox Touch Controller (Nintendo DS / GBA SP feel!)
    //  - Physical Bluetooth/USB controller paired -> Rich Tabletop Companion Deck (telemetry + 1-tap controls)
    //  - User can flip between both anytime via the header switcher!
    bool useTouchPad = false;
    if (viewState.tabletopOverrideSet) {
        useTouchPad = viewState.tabletopPreferTouchOverride;
    } else if (config.input.touchControlsMode == TouchControlsMode::AlwaysOn) {
        useTouchPad = true;
    } else if (config.input.touchControlsMode == TouchControlsMode::Off) {
        useTouchPad = false;
    } else {
        useTouchPad = !(viewState.connectedGamepads > 0 && config.tabletopPreferCompanionWithGamepad);
    }

    const float headerH = 44.0f;

    // Dedicated OLED bottom deck backdrop + glowing emerald hinge hairline + mode switcher bar
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + deckTopY), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(vp->Size.x, useTouchPad ? headerH : deckH), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(1.0f);

    constexpr ImGuiWindowFlags kDeckFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, kColCanvas);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.133f, 0.820f, 0.392f, 0.30f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 8.0f));

    bool configChanged = false;
    if (ImGui::Begin("##FoldTabletopDeck", nullptr, kDeckFlags)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSz = ImGui::GetWindowSize();
        // Subtle glowing emerald hinge accent line
        dl->AddRectFilledMultiColor(
            ImVec2(winPos.x, winPos.y),
            ImVec2(winPos.x + winSz.x, winPos.y + 2.5f),
            toU32(kColEmerald, 0.15f), toU32(kColEmeraldHi, 0.75f),
            toU32(kColEmeraldHi, 0.75f), toU32(kColEmerald, 0.15f));

        // Top Deck Bar: Tabletop Badge | Live Telemetry | Mode Switcher | Overlay Button
        ImGui::PushFont(fontSmall_);
        const ImVec4 badgeBd(0.133f, 0.820f, 0.392f, 0.45f);
        drawPillBadge("TABLETOP", kColEmeraldTint, kColEmeraldHi, &badgeBd);

        const auto& s = viewState.stats;
        if (winSz.x >= 520.0f) {
            ImGui::SameLine(0.0f, 10.0f);
            ImGui::PushFont(fontMono_);
            ImGui::TextColored(kColTextMuted, "%.0f FPS · %.1f Mbps · %.0fms RTT", s.fps, s.bitrateMbps, s.rttMs);
            ImGui::PopFont();
        }

        const float menuBtnW = 86.0f;
        const float switchW = 196.0f;
        const float rightX = std::max(110.0f, winSz.x - (menuBtnW + switchW + 24.0f));
        ImGui::SameLine(rightX);
        int deckMode = useTouchPad ? 0 : 1;
        const char* modeLabels[] = { "Touch Pad", "Companion" };
        if (fluentSegmentedControl("##tt_mode", &deckMode, modeLabels, 2, switchW, 28.0f, true)) {
            viewState.tabletopOverrideSet = true;
            viewState.tabletopPreferTouchOverride = (deckMode == 0);
            useTouchPad = (deckMode == 0);
        }
        ImGui::SameLine(0.0f, 8.0f);
        if (fluentSecondaryButton("Menu", ImVec2(menuBtnW, 28.0f))) {
            viewState.showInStreamDrawer = !viewState.showInStreamDrawer;
        }
        ImGui::PopFont();

        if (!useTouchPad) {
            drawHairlineDivider();
            const float bodyAvailW = ImGui::GetContentRegionAvail().x;
            const float bodyAvailH = ImGui::GetContentRegionAvail().y;
            const bool twoCol = (bodyAvailW >= 540.0f);
            const float colGap = 12.0f;
            const float leftW = twoCol ? (bodyAvailW - colGap) * 0.48f : bodyAvailW;
            const float rightW = twoCol ? (bodyAvailW - colGap - leftW) : bodyAvailW;

            // Left Column: Live Stream Telemetry Sparkline + Cinema Color Controls
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
            ImGui::BeginChild("##TTTelemetry", ImVec2(leftW, twoCol ? bodyAvailH : 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding |
                                  (twoCol ? ImGuiChildFlags_None : ImGuiChildFlags_AutoResizeY));
            {
                ImGui::PushFont(fontSemibold_);
                ImGui::TextColored(kColEmeraldHi, "Stream Telemetry");
                ImGui::PopFont();
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::PushFont(fontSmall_);
                const char* hwLabel = !s.hardwareDecoderName.empty() ? s.hardwareDecoderName.c_str() : "MEDIACODEC";
                drawPillBadge(hwLabel, kColEmeraldTint, kColEmeraldHi);
                ImGui::PopFont();

                ImGui::PushFont(fontMono_);
                ImGui::TextColored(kColTextPrimary, "%.1f FPS  ·  %ux%u  ·  %.1f Mbps",
                                   s.fps, s.videoWidth, s.videoHeight, s.bitrateMbps);
                ImGui::TextColored(kColTextMuted, "DEC %.2fms · REN %.2fms · RTT %.1fms · LOSS %.2f%%",
                                   s.decodeTimeMs, s.renderTimeMs, s.rttMs, s.packetLossPct);
                ImGui::PopFont();

                // Large live bitrate sparkline
                const float spW = ImGui::GetContentRegionAvail().x;
                const float spH = 44.0f;
                const ImVec2 p0 = ImGui::GetCursorScreenPos();
                ImGui::Dummy(ImVec2(spW, spH));
                ImDrawList* sdl = ImGui::GetWindowDrawList();
                sdl->AddRectFilled(p0, ImVec2(p0.x + spW, p0.y + spH), toU32(kColSurface), 6.0f);
                if (historyCount_ >= 2) {
                    float maxVal = 10.0f;
                    for (size_t k = 0; k < historyCount_; ++k) {
                        const size_t idx = (historyHead_ + kSparklineSamples - historyCount_ + k) % kSparklineSamples;
                        maxVal = std::max(maxVal, bitrateHistory_[idx]);
                    }
                    ImVec2 pts[kSparklineSamples];
                    for (size_t k = 0; k < historyCount_; ++k) {
                        const size_t idx = (historyHead_ + kSparklineSamples - historyCount_ + k) % kSparklineSamples;
                        const float x = p0.x + 4.0f + (spW - 8.0f) * (static_cast<float>(k) / static_cast<float>(historyCount_ - 1));
                        const float norm = std::clamp(bitrateHistory_[idx] / maxVal, 0.0f, 1.0f);
                        const float y = p0.y + spH - 4.0f - norm * (spH - 10.0f);
                        pts[k] = ImVec2(x, y);
                    }
                    for (size_t k = 0; k < historyCount_; ++k) {
                        sdl->AddLine(ImVec2(pts[k].x, p0.y + spH - 4.0f), pts[k],
                                     ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, 0.22f)), 1.5f);
                    }
                    sdl->AddPolyline(pts, static_cast<int>(historyCount_), toU32(kColEmeraldHi), 0, 2.0f);
                }

                ImGui::Spacing();
                ImGui::PushFont(fontSmall_);
                ImGui::TextColored(kColTextMuted, "OLED Cinema Color Grade");
                ImGui::PopFont();
                const float gGap = 6.0f;
                const float gBtnW = (ImGui::GetContentRegionAvail().x - gGap * 2.0f) / 3.0f;
                if (fluentSecondaryButton("Neutral", ImVec2(gBtnW, 30.0f))) {
                    config.video.vibrance = 0.0f;
                    config.video.contrastBoost = 0.0f;
                    config.video.theaterAmbientGlow = false;
                    configChanged = true;
                }
                ImGui::SameLine(0.0f, gGap);
                if (fluentSecondaryButton("OLED Punch", ImVec2(gBtnW, 30.0f))) {
                    config.video.vibrance = 0.14f;
                    config.video.contrastBoost = 0.08f;
                    config.video.theaterAmbientGlow = true;
                    configChanged = true;
                }
                ImGui::SameLine(0.0f, gGap);
                if (fluentSecondaryButton("Vivid", ImVec2(gBtnW, 30.0f))) {
                    config.video.vibrance = 0.28f;
                    config.video.contrastBoost = 0.14f;
                    config.video.theaterAmbientGlow = true;
                    configChanged = true;
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();

            if (twoCol) {
                ImGui::SameLine(0.0f, colGap);
            } else {
                ImGui::Spacing();
            }

            // Right Column: 3x2 Quick Action Deck
            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColCard);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
            ImGui::BeginChild("##TTActions", ImVec2(rightW, twoCol ? bodyAvailH : 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding |
                                  (twoCol ? ImGuiChildFlags_None : ImGuiChildFlags_AutoResizeY));
            {
                const float gap = 8.0f;
                const float tW = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
                const float tH = std::clamp((ImGui::GetContentRegionAvail().y - gap) * 0.48f, 64.0f, 96.0f);

                if (fluentQuickTile("##tt_guide", drawIconGuide, "Xbox Guide", "Home",
                                    ImVec2(tW, tH), true, false, fontSmall_)) {
                    if (callbacks.onSendGuideButton) callbacks.onSendGuideButton();
                }
                ImGui::SameLine(0.0f, gap);
                if (fluentQuickTile("##tt_hud", drawIconHud, "Perf HUD", config.showPerfHud ? "On" : "Off",
                                    ImVec2(tW, tH), config.showPerfHud, false, fontSmall_)) {
                    config.showPerfHud = !config.showPerfHud;
                    configChanged = true;
                }
                ImGui::SameLine(0.0f, gap);
                if (fluentQuickTile("##tt_disc", drawIconPower, "End Stream", "Exit",
                                    ImVec2(tW, tH), false, true, fontSmall_)) {
                    if (callbacks.onDisconnect) callbacks.onDisconnect();
                }

                ImGui::Dummy(ImVec2(0.0f, gap * 0.5f));
                if (fluentQuickTile("##tt_kf", drawIconKeyframe, "Keyframe", "Refresh",
                                    ImVec2(tW, tH), false, false, fontSmall_)) {
                    if (callbacks.onRequestKeyframe) callbacks.onRequestKeyframe();
                }
                ImGui::SameLine(0.0f, gap);
                if (fluentQuickTile("##tt_mic", drawIconMic, config.audio.micMuted ? "Unmute" : "Mute Mic",
                                    config.audio.micEnabled ? "Active" : "Off",
                                    ImVec2(tW, tH), !config.audio.micMuted && config.audio.micEnabled, false, fontSmall_)) {
                    if (!config.audio.micEnabled) {
                        config.audio.micEnabled = true;
                        config.audio.micMuted = false;
                    } else {
                        config.audio.micMuted = !config.audio.micMuted;
                    }
                    configChanged = true;
                }
                ImGui::SameLine(0.0f, gap);
                if (fluentQuickTile("##tt_amb", drawIconFullscreen, "Ambilight",
                                    config.video.theaterAmbientGlow ? "On" : "Off",
                                    ImVec2(tW, tH), config.video.theaterAmbientGlow, false, fontSmall_)) {
                    config.video.theaterAmbientGlow = !config.video.theaterAmbientGlow;
                    configChanged = true;
                }
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);

    if (configChanged && callbacks.onConfigChanged) {
        callbacks.onConfigChanged();
    }

    if (useTouchPad && !viewState.showInStreamDrawer) {
        renderAndroidTouchGamepad(config, viewState, callbacks, deckTopY + headerH, vp->Size.y, true);
    } else {
        viewState.virtualGamepadActive = false;
        viewState.virtualGamepadState = GamepadState{};
        leftStickPointerId_ = -1;
        rightStickPointerId_ = -1;
        prevVirtualButtonMask_ = 0;
    }
}

void UiManager::renderAndroidTouchGamepad(const AppConfig& config,
                                          UiViewState& viewState,
                                          const UiCallbacks& callbacks,
                                          float regionTopY,
                                          float regionBottomY,
                                          bool solidBackdrop) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float w = vp->Size.x;
    const float h = std::max(120.0f, regionBottomY - regionTopY);
    const float alpha = solidBackdrop ? 0.92f : std::clamp(config.input.touchControlsOpacity, 0.20f, 0.90f);

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (solidBackdrop) {
        dl->AddRectFilled(ImVec2(0.0f, regionTopY), ImVec2(w, regionBottomY), toU32(kColCanvas));
    }

    // Proportional ergonomic layout that adapts cleanly to cover landscape, 8" flat, and Tabletop bottom half
    const float minSide = std::min(w * 0.50f, h);
    const float stickR = std::clamp(minSide * 0.22f, 38.0f, 64.0f);
    const float knobR = stickR * 0.44f;
    const float btnR = std::clamp(minSide * 0.088f, 19.0f, 28.0f);
    const float dpadR = std::clamp(minSide * 0.165f, 32.0f, 52.0f);
    const float padX = std::clamp(w * 0.045f, 14.0f, 34.0f);
    const float padY = std::clamp(h * 0.06f, 10.0f, 26.0f);

    const bool wide = (w >= 480.0f);
    const float topRowY = regionTopY + padY + 18.0f;
    const float shoulderW = std::clamp(w * 0.125f, 52.0f, 84.0f);
    const float shoulderH = 30.0f;

    // Trigger & Bumper rectangles
    const ImVec2 ltMin(padX, topRowY);
    const ImVec2 ltMax(padX + shoulderW, topRowY + shoulderH);
    const ImVec2 lbMin(padX + shoulderW + 10.0f, topRowY);
    const ImVec2 lbMax(padX + shoulderW * 2.0f + 10.0f, topRowY + shoulderH);

    const ImVec2 rtMax(w - padX, topRowY + shoulderH);
    const ImVec2 rtMin(rtMax.x - shoulderW, topRowY);
    const ImVec2 rbMax(rtMin.x - 10.0f, topRowY + shoulderH);
    const ImVec2 rbMin(rbMax.x - shoulderW, topRowY);

    // Dual thumbsticks + D-Pad + ABXY centers
    const ImVec2 lsCenter(padX + stickR + 8.0f,
                          wide ? (regionTopY + h * 0.50f) : (regionBottomY - stickR - padY - 12.0f));
    const ImVec2 dpadCenter(wide ? (lsCenter.x + stickR + dpadR + 14.0f) : (padX + dpadR + 8.0f),
                            wide ? (regionBottomY - dpadR - padY - 4.0f) : (lsCenter.y - stickR - dpadR - 14.0f));

    const float abxySpread = btnR * 2.15f;
    const ImVec2 abxyCenter(w - padX - abxySpread - btnR - 4.0f,
                            wide ? (regionTopY + h * 0.47f) : (regionBottomY - abxySpread - btnR - padY - 10.0f));
    const ImVec2 rsCenter(wide ? (abxyCenter.x - abxySpread - stickR - 6.0f) : (w - padX - stickR - 8.0f),
                          wide ? (regionBottomY - stickR - padY - 4.0f) : (abxyCenter.y - abxySpread - stickR - 16.0f));

    const ImVec2 posA(abxyCenter.x, abxyCenter.y + abxySpread);
    const ImVec2 posB(abxyCenter.x + abxySpread, abxyCenter.y);
    const ImVec2 posX(abxyCenter.x - abxySpread, abxyCenter.y);
    const ImVec2 posY(abxyCenter.x, abxyCenter.y - abxySpread);

    // Center micro buttons (View | Guide | Menu | Overlay)
    const float centerY = solidBackdrop ? (regionTopY + 26.0f) : (regionTopY + padY + 32.0f);
    const float cx = w * 0.5f;
    const ImVec2 viewPos(cx - 64.0f, centerY);
    const ImVec2 guidePos(cx, centerY);
    const ImVec2 menuPos(cx + 64.0f, centerY);
    const float microR = 17.0f;

    // L3 / R3 click pills
    const ImVec2 l3Pos(lsCenter.x, lsCenter.y + stickR + 18.0f);
    const ImVec2 r3Pos(rsCenter.x, rsCenter.y + stickR + 18.0f);
    const float clickR = 14.0f;

    // Floating Drawer Menu trigger in flat mode
    const ImVec2 drawerBtnMin(cx - 42.0f, regionBottomY - 34.0f);
    const ImVec2 drawerBtnMax(cx + 42.0f, regionBottomY - 8.0f);

    // Evaluate multi-touch pointers
    GamepadState gs{};
    gs.index = 0;
    gs.connected = true;

    auto pointerStillDown = [&](int id, float& outX, float& outY) -> bool {
        if (id < 0) return false;
        for (const auto& p : activeTouchPointers_) {
            if (p.id == id) {
                outX = p.x;
                outY = p.y;
                return true;
            }
        }
        return false;
    };

    auto distSq = [](float ax, float ay, float bx, float by) {
        const float dx = ax - bx;
        const float dy = ay - by;
        return dx * dx + dy * dy;
    };

    auto inRect = [](float px, float py, ImVec2 rMin, ImVec2 rMax) {
        return px >= rMin.x && px <= rMax.x && py >= rMin.y && py <= rMax.y;
    };

    // Maintain locked stick pointer IDs first
    float lsPx = 0.0f, lsPy = 0.0f;
    if (!pointerStillDown(leftStickPointerId_, lsPx, lsPy)) {
        leftStickPointerId_ = -1;
    }
    float rsPx = 0.0f, rsPy = 0.0f;
    if (!pointerStillDown(rightStickPointerId_, rsPx, rsPy)) {
        rightStickPointerId_ = -1;
    }

    // Assign free pointers to sticks or buttons
    bool drawerTapped = false;
    for (const auto& p : activeTouchPointers_) {
        if (p.y < regionTopY) continue;
        if (p.id == leftStickPointerId_ || p.id == rightStickPointerId_) continue;

        if (leftStickPointerId_ < 0 && distSq(p.x, p.y, lsCenter.x, lsCenter.y) <= (stickR * 1.25f) * (stickR * 1.25f)) {
            leftStickPointerId_ = p.id;
            leftStickOriginX_ = lsCenter.x;
            leftStickOriginY_ = lsCenter.y;
            lsPx = p.x;
            lsPy = p.y;
            continue;
        }
        if (rightStickPointerId_ < 0 && distSq(p.x, p.y, rsCenter.x, rsCenter.y) <= (stickR * 1.25f) * (stickR * 1.25f)) {
            rightStickPointerId_ = p.id;
            rightStickOriginX_ = rsCenter.x;
            rightStickOriginY_ = rsCenter.y;
            rsPx = p.x;
            rsPy = p.y;
            continue;
        }

        // Shoulders & Triggers
        if (inRect(p.x, p.y, ltMin, ltMax)) gs.leftTrigger = 1.0f;
        if (inRect(p.x, p.y, lbMin, lbMax)) gs.leftShoulder = true;
        if (inRect(p.x, p.y, rtMin, rtMax)) gs.rightTrigger = 1.0f;
        if (inRect(p.x, p.y, rbMin, rbMax)) gs.rightShoulder = true;

        // ABXY diamond
        const float hitR = btnR * 1.25f;
        if (distSq(p.x, p.y, posA.x, posA.y) <= hitR * hitR) gs.a = true;
        if (distSq(p.x, p.y, posB.x, posB.y) <= hitR * hitR) gs.b = true;
        if (distSq(p.x, p.y, posX.x, posX.y) <= hitR * hitR) gs.x = true;
        if (distSq(p.x, p.y, posY.x, posY.y) <= hitR * hitR) gs.y = true;

        // D-Pad (supports smooth 8-way diagonals!)
        const float ddx = p.x - dpadCenter.x;
        const float ddy = p.y - dpadCenter.y;
        const float dLen = std::sqrt(ddx * ddx + ddy * ddy);
        if (dLen <= dpadR * 1.25f && dLen >= dpadR * 0.18f) {
            if (ddx < -dpadR * 0.25f) gs.dpadLeft = true;
            if (ddx >  dpadR * 0.25f) gs.dpadRight = true;
            if (ddy < -dpadR * 0.25f) gs.dpadUp = true;
            if (ddy >  dpadR * 0.25f) gs.dpadDown = true;
        }

        // Center micro buttons
        if (distSq(p.x, p.y, viewPos.x, viewPos.y) <= (microR * 1.3f) * (microR * 1.3f)) gs.view = true;
        if (distSq(p.x, p.y, guidePos.x, guidePos.y) <= (microR * 1.3f) * (microR * 1.3f)) gs.nexus = true;
        if (distSq(p.x, p.y, menuPos.x, menuPos.y) <= (microR * 1.3f) * (microR * 1.3f)) gs.menu = true;

        // L3 / R3
        if (l3Pos.y + clickR <= regionBottomY && distSq(p.x, p.y, l3Pos.x, l3Pos.y) <= (clickR * 1.35f) * (clickR * 1.35f)) {
            gs.leftThumb = true;
        }
        if (r3Pos.y + clickR <= regionBottomY && distSq(p.x, p.y, r3Pos.x, r3Pos.y) <= (clickR * 1.35f) * (clickR * 1.35f)) {
            gs.rightThumb = true;
        }

        // Flat mode bottom-center overlay drawer button
        if (!solidBackdrop && inRect(p.x, p.y, drawerBtnMin, drawerBtnMax)) {
            drawerTapped = true;
        }
    }

    // Compute normalized analog stick vectors (Xbox Y is +1 up)
    ImVec2 lsKnob = lsCenter;
    if (leftStickPointerId_ >= 0) {
        float dx = lsPx - leftStickOriginX_;
        float dy = lsPy - leftStickOriginY_;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len > stickR) {
            dx = (dx / len) * stickR;
            dy = (dy / len) * stickR;
        }
        lsKnob = ImVec2(lsCenter.x + dx, lsCenter.y + dy);
        gs.leftThumbX = std::clamp(dx / stickR, -1.0f, 1.0f);
        gs.leftThumbY = std::clamp(-dy / stickR, -1.0f, 1.0f);
    }

    ImVec2 rsKnob = rsCenter;
    if (rightStickPointerId_ >= 0) {
        float dx = rsPx - rightStickOriginX_;
        float dy = rsPy - rightStickOriginY_;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len > stickR) {
            dx = (dx / len) * stickR;
            dy = (dy / len) * stickR;
        }
        rsKnob = ImVec2(rsCenter.x + dx, rsCenter.y + dy);
        gs.rightThumbX = std::clamp(dx / stickR, -1.0f, 1.0f);
        gs.rightThumbY = std::clamp(-dy / stickR, -1.0f, 1.0f);
    }

    // Subtle Android haptic click on rising edge of virtual buttons
    uint32_t mask = 0;
    if (gs.a) mask |= (1u << 0);
    if (gs.b) mask |= (1u << 1);
    if (gs.x) mask |= (1u << 2);
    if (gs.y) mask |= (1u << 3);
    if (gs.leftShoulder) mask |= (1u << 4);
    if (gs.rightShoulder) mask |= (1u << 5);
    if (gs.leftTrigger > 0.5f) mask |= (1u << 6);
    if (gs.rightTrigger > 0.5f) mask |= (1u << 7);
    if (gs.dpadUp) mask |= (1u << 8);
    if (gs.dpadDown) mask |= (1u << 9);
    if (gs.dpadLeft) mask |= (1u << 10);
    if (gs.dpadRight) mask |= (1u << 11);
    if (gs.view) mask |= (1u << 12);
    if (gs.menu) mask |= (1u << 13);
    if (gs.nexus) mask |= (1u << 14);
    if (gs.leftThumb) mask |= (1u << 15);
    if (gs.rightThumb) mask |= (1u << 16);
    if (drawerTapped) mask |= (1u << 17);

    const uint32_t newlyPressed = mask & ~prevVirtualButtonMask_;
    if (newlyPressed != 0 && config.input.touchControlsHaptics) {
        const bool heavy = (newlyPressed & ((1u << 6) | (1u << 7) | (1u << 14))) != 0;
        androidTriggerHapticTick(heavy);
    }
    if ((newlyPressed & (1u << 17)) != 0) {
        viewState.showInStreamDrawer = true;
    }
    if ((newlyPressed & (1u << 14)) != 0 && callbacks.onSendGuideButton) {
        callbacks.onSendGuideButton();
    }
    prevVirtualButtonMask_ = mask;

    viewState.virtualGamepadActive = true;
    viewState.virtualGamepadState = gs;

    // ---- Draw Crisp Fluent Dark Translucent Virtual Xbox Controller ----
    auto drawPill = [&](ImVec2 rMin, ImVec2 rMax, const char* label, bool active) {
        const ImVec4 fill = active ? ImVec4(0.086f, 0.639f, 0.290f, alpha * 0.85f)
                                   : ImVec4(0.08f, 0.11f, 0.15f, alpha * 0.72f);
        const ImVec4 border = active ? ImVec4(0.133f, 0.820f, 0.392f, alpha)
                                     : ImVec4(1.0f, 1.0f, 1.0f, alpha * 0.26f);
        dl->AddRectFilled(rMin, rMax, ImGui::GetColorU32(fill), 12.0f);
        dl->AddRect(rMin, rMax, ImGui::GetColorU32(border), 12.0f, 0, active ? 2.0f : 1.2f);
        ImGui::PushFont(fontSemibold_);
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2((rMin.x + rMax.x - ts.x) * 0.5f, (rMin.y + rMax.y - ts.y) * 0.5f),
                    ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, std::min(1.0f, alpha + 0.25f))), label);
        ImGui::PopFont();
    };

    auto drawCircleBtn = [&](ImVec2 center, float r, const char* label, ImVec4 accent, bool active) {
        const ImVec4 fill = active
                                ? ImVec4(accent.x, accent.y, accent.z, std::min(1.0f, alpha * 0.88f))
                                : ImVec4(0.08f, 0.11f, 0.15f, alpha * 0.72f);
        const ImVec4 border = ImVec4(accent.x, accent.y, accent.z, active ? 1.0f : alpha * 0.78f);
        dl->AddCircleFilled(center, r, ImGui::GetColorU32(fill), 28);
        dl->AddCircle(center, r, ImGui::GetColorU32(border), 28, active ? 2.4f : 1.5f);
        ImGui::PushFont(r >= 18.0f ? fontSemibold_ : fontSmall_);
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f),
                    ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, std::min(1.0f, alpha + 0.30f))), label);
        ImGui::PopFont();
    };

    auto drawStick = [&](ImVec2 center, ImVec2 knob, const char* tag, bool engaged) {
        dl->AddCircleFilled(center, stickR, ImGui::GetColorU32(ImVec4(0.06f, 0.085f, 0.12f, alpha * 0.55f)), 36);
        dl->AddCircle(center, stickR,
                      ImGui::GetColorU32(engaged ? ImVec4(0.133f, 0.820f, 0.392f, std::min(1.0f, alpha + 0.2f))
                                                 : ImVec4(1.0f, 1.0f, 1.0f, alpha * 0.25f)),
                      36, engaged ? 2.0f : 1.3f);
        dl->AddCircleFilled(knob, knobR,
                            ImGui::GetColorU32(engaged ? ImVec4(0.10f, 0.65f, 0.31f, std::min(1.0f, alpha + 0.18f))
                                                       : ImVec4(0.18f, 0.24f, 0.32f, alpha * 0.88f)),
                            28);
        dl->AddCircle(knob, knobR, ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha * 0.45f)), 28, 1.4f);
        ImGui::PushFont(fontSmall_);
        const ImVec2 ts = ImGui::CalcTextSize(tag);
        dl->AddText(ImVec2(knob.x - ts.x * 0.5f, knob.y - ts.y * 0.5f),
                    ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, std::min(1.0f, alpha + 0.2f))), tag);
        ImGui::PopFont();
    };

    // Draw Shoulders & Triggers
    drawPill(ltMin, ltMax, "LT", gs.leftTrigger > 0.5f);
    drawPill(lbMin, lbMax, "LB", gs.leftShoulder);
    drawPill(rtMin, rtMax, "RT", gs.rightTrigger > 0.5f);
    drawPill(rbMin, rbMax, "RB", gs.rightShoulder);

    // Draw Dual Thumbsticks
    drawStick(lsCenter, lsKnob, "L", leftStickPointerId_ >= 0);
    drawStick(rsCenter, rsKnob, "R", rightStickPointerId_ >= 0);

    // Draw D-Pad Cross
    {
        const float armW = dpadR * 0.56f;
        const ImU32 baseCol = ImGui::GetColorU32(ImVec4(0.08f, 0.11f, 0.15f, alpha * 0.72f));
        const ImU32 hiCol = ImGui::GetColorU32(ImVec4(0.133f, 0.820f, 0.392f, std::min(1.0f, alpha * 0.88f)));
        const ImU32 bdCol = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha * 0.28f));

        dl->AddRectFilled(ImVec2(dpadCenter.x - armW * 0.5f, dpadCenter.y - dpadR),
                          ImVec2(dpadCenter.x + armW * 0.5f, dpadCenter.y - armW * 0.45f), gs.dpadUp ? hiCol : baseCol, 6.0f);
        dl->AddRectFilled(ImVec2(dpadCenter.x - armW * 0.5f, dpadCenter.y + armW * 0.45f),
                          ImVec2(dpadCenter.x + armW * 0.5f, dpadCenter.y + dpadR), gs.dpadDown ? hiCol : baseCol, 6.0f);
        dl->AddRectFilled(ImVec2(dpadCenter.x - dpadR, dpadCenter.y - armW * 0.5f),
                          ImVec2(dpadCenter.x - armW * 0.45f, dpadCenter.y + armW * 0.5f), gs.dpadLeft ? hiCol : baseCol, 6.0f);
        dl->AddRectFilled(ImVec2(dpadCenter.x + armW * 0.45f, dpadCenter.y - armW * 0.5f),
                          ImVec2(dpadCenter.x + dpadR, dpadCenter.y + armW * 0.5f), gs.dpadRight ? hiCol : baseCol, 6.0f);
        dl->AddCircleFilled(dpadCenter, armW * 0.58f, baseCol, 16);
        dl->AddCircle(dpadCenter, dpadR, bdCol, 32, 1.1f);
    }

    // Draw Classic Xbox Color-Coded ABXY Diamond
    drawCircleBtn(posA, btnR, "A", ImVec4(0.133f, 0.820f, 0.392f, 1.0f), gs.a);
    drawCircleBtn(posB, btnR, "B", ImVec4(0.937f, 0.267f, 0.267f, 1.0f), gs.b);
    drawCircleBtn(posX, btnR, "X", ImVec4(0.220f, 0.620f, 0.980f, 1.0f), gs.x);
    drawCircleBtn(posY, btnR, "Y", ImVec4(0.961f, 0.720f, 0.160f, 1.0f), gs.y);

    // Draw View / Xbox Guide / Menu
    drawCircleBtn(viewPos, microR, "VW", ImVec4(0.75f, 0.82f, 0.90f, 1.0f), gs.view);
    drawCircleBtn(guidePos, microR + 3.0f, "X", kColEmeraldHi, gs.nexus);
    drawCircleBtn(menuPos, microR, "MN", ImVec4(0.75f, 0.82f, 0.90f, 1.0f), gs.menu);

    // Draw L3 / R3 click pills if room allows
    if (l3Pos.y + clickR <= regionBottomY) {
        drawCircleBtn(l3Pos, clickR, "L3", ImVec4(0.72f, 0.78f, 0.86f, 1.0f), gs.leftThumb);
    }
    if (r3Pos.y + clickR <= regionBottomY) {
        drawCircleBtn(r3Pos, clickR, "R3", ImVec4(0.72f, 0.78f, 0.86f, 1.0f), gs.rightThumb);
    }

    if (!solidBackdrop) {
        drawPill(drawerBtnMin, drawerBtnMax, "Menu", drawerTapped);
    }
}
#endif

} // namespace xcited
