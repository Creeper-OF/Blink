#include "Blink/Core/Theme.h"

#include <algorithm>
#include <dwmapi.h>
#include <windows.h>

namespace blink::core {

bool QuerySystemDarkMode() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    const LSTATUS status = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);
    if (status != ERROR_SUCCESS) {
        return true;
    }
    return value == 0;
}

ColorRgba QuerySystemAccentColor() {
    DWORD color = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&color, &opaque))) {
        const float r = static_cast<float>((color >> 16) & 0xFF) / 255.0f;
        const float g = static_cast<float>((color >> 8) & 0xFF) / 255.0f;
        const float b = static_cast<float>(color & 0xFF) / 255.0f;
        return {r, g, b, 1.0f};
    }
    return {0.29f, 0.62f, 1.00f, 1.0f};
}

ThemePalette ResolvePalette(const ThemeConfig& cfg) {
    const bool dark = (cfg.color_mode == ColorMode::Dark) ||
                      (cfg.color_mode == ColorMode::System && QuerySystemDarkMode());
    const float op = std::clamp(cfg.surface_opacity, 0.10f, 1.0f);
    const float glass = std::clamp(cfg.glass_intensity, 0.0f, 1.0f);
    const bool is_solid = (cfg.backdrop == BackdropMode::Solid) || (glass <= 0.02f);
    // When Solid OR Glass Intensity == 0%: pure transparent glass (no blur), opacity controlled by op.
    // When Acrylic: ACCENT_ENABLE_ACRYLICBLURBEHIND provides the frosted blur, keep window_tint light!
    const float glass_tint_alpha = is_solid
        ? std::clamp(op * 0.92f, 0.06f, 0.98f)
        : (cfg.backdrop == BackdropMode::Acrylic
               ? std::clamp(glass * 0.18f * op, 0.02f, 0.45f)
               : std::clamp(glass * 0.48f * op, 0.02f, 0.80f));

    ThemePalette p{};
    p.is_dark = dark;
    p.accent = cfg.accent;
    p.accent_subtle = {cfg.accent.r, cfg.accent.g, cfg.accent.b, dark ? 0.28f : 0.18f};
    p.danger = {0.91f, 0.27f, 0.27f, 1.0f};

    if (dark) {
        const float luma = is_solid ? 0.08f : (0.08f + 0.10f * glass);
        p.window_tint = {luma, luma + 0.01f, luma + 0.03f, glass_tint_alpha};
        p.sidebar_bg = {0.11f, 0.12f, 0.15f,
                        is_solid ? std::clamp(op * 0.48f, 0.05f, 0.96f)
                                 : std::clamp((0.12f + 0.42f * glass) * op, 0.04f, 0.95f)};
        p.card_bg = {0.14f, 0.15f, 0.19f,
                     is_solid ? std::clamp(op * 0.56f, 0.06f, 0.98f)
                              : std::clamp((0.18f + 0.46f * glass) * op, 0.06f, 0.96f)};
        p.card_hover = {0.24f, 0.27f, 0.34f, std::clamp(op * 0.68f + 0.14f, 0.18f, 0.92f)};
        p.card_active = {0.20f, 0.23f, 0.29f, std::clamp(op * 0.72f + 0.12f, 0.18f, 0.95f)};
        p.border = {1.0f, 1.0f, 1.0f, is_solid ? (0.16f + 0.06f * op) : (0.10f + 0.08f * glass)};
        p.text_primary = {0.97f, 0.98f, 1.00f, 1.0f};
        p.text_secondary = {0.74f, 0.78f, 0.84f, 1.0f};
    } else {
        const float luma = is_solid ? 0.97f : (0.94f + 0.05f * glass);
        p.window_tint = {luma, luma + 0.01f, 1.0f, glass_tint_alpha};
        p.sidebar_bg = {0.96f, 0.97f, 1.0f,
                        is_solid ? std::clamp(op * 0.52f, 0.06f, 0.96f)
                                 : std::clamp((0.16f + 0.44f * glass) * op, 0.05f, 0.95f)};
        p.card_bg = {1.0f, 1.0f, 1.0f,
                     is_solid ? std::clamp(op * 0.62f, 0.08f, 0.98f)
                              : std::clamp((0.22f + 0.48f * glass) * op, 0.08f, 0.96f)};
        p.card_hover = {0.92f, 0.94f, 0.98f, std::clamp(op * 0.72f + 0.12f, 0.20f, 0.92f)};
        p.card_active = {1.0f, 1.0f, 1.0f, std::clamp(op * 0.78f + 0.10f, 0.22f, 0.95f)};
        p.border = {0.0f, 0.0f, 0.0f, is_solid ? (0.14f + 0.05f * op) : (0.09f + 0.06f * glass)};
        p.text_primary = {0.09f, 0.11f, 0.14f, 1.0f};
        p.text_secondary = {0.36f, 0.40f, 0.46f, 1.0f};
    }
    return p;
}

const wchar_t* BackdropModeLabel(BackdropMode mode) {
    switch (mode) {
    case BackdropMode::Mica: return L"Mica";
    case BackdropMode::MicaAlt: return L"Mica Alt";
    case BackdropMode::Acrylic: return L"Acrylic 毛玻璃";
    case BackdropMode::Solid: return L"纯色";
    }
    return L"Mica";
}

const wchar_t* AnimationPresetLabel(AnimationPreset preset) {
    switch (preset) {
    case AnimationPreset::None: return L"无动效";
    case AnimationPreset::Fast: return L"轻快";
    case AnimationPreset::Smooth: return L"丝滑弹簧";
    }
    return L"丝滑弹簧";
}

} // namespace blink::core
