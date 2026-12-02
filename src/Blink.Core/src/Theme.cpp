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
    const bool is_solid = (cfg.backdrop == BackdropMode::Solid);
    // In Solid mode (DWMSBT_NONE), lowering surface_opacity yields pure crystal-clear glass transparency.
    // In Mica/Acrylic modes, glass_intensity controls frosted haze and surface_opacity controls overall opacity.
    const float frost_boost = 0.06f + 0.34f * glass;
    const float glass_tint_alpha = is_solid
        ? op
        : std::clamp((frost_boost * 0.65f + 0.35f * op) * op, 0.02f, 0.96f);

    ThemePalette p{};
    p.is_dark = dark;
    p.accent = cfg.accent;
    p.accent_subtle = {cfg.accent.r, cfg.accent.g, cfg.accent.b, dark ? 0.26f : 0.18f};
    p.danger = {0.91f, 0.27f, 0.27f, 1.0f};

    if (dark) {
        const float luma = is_solid ? 0.09f : (0.08f + 0.06f * glass);
        p.window_tint = {luma, luma + 0.01f, luma + 0.03f, glass_tint_alpha};
        p.sidebar_bg = {0.12f, 0.13f, 0.16f,
                        is_solid ? std::clamp(op * 0.55f, 0.08f, 0.96f)
                                 : std::clamp((0.28f + 0.28f * glass) * op, 0.08f, 0.96f)};
        p.card_bg = {0.15f, 0.16f, 0.20f,
                     is_solid ? std::clamp(op * 0.65f, 0.10f, 0.98f)
                              : std::clamp((0.46f + 0.30f * glass) * op, 0.12f, 0.98f)};
        p.card_hover = {0.24f, 0.26f, 0.32f,
                        is_solid ? std::clamp(op * 0.80f + 0.12f, 0.22f, 0.96f)
                                 : std::clamp(0.76f * op + 0.12f, 0.25f, 0.96f)};
        p.card_active = {0.20f, 0.22f, 0.28f,
                         is_solid ? std::clamp(op * 0.82f + 0.10f, 0.22f, 0.98f)
                                  : std::clamp(0.84f * op + 0.10f, 0.30f, 0.98f)};
        p.border = {1.0f, 1.0f, 1.0f, is_solid ? (0.14f + 0.06f * op) : (0.08f + 0.07f * glass)};
        p.text_primary = {0.96f, 0.97f, 0.99f, 1.0f};
        p.text_secondary = {0.72f, 0.76f, 0.82f, 1.0f};
    } else {
        const float luma = is_solid ? 0.97f : (0.95f + 0.04f * glass);
        p.window_tint = {luma, luma + 0.01f, 1.0f, glass_tint_alpha};
        p.sidebar_bg = {0.96f, 0.97f, 1.0f,
                        is_solid ? std::clamp(op * 0.58f, 0.10f, 0.96f)
                                 : std::clamp((0.34f + 0.30f * glass) * op, 0.10f, 0.96f)};
        p.card_bg = {1.0f, 1.0f, 1.0f,
                     is_solid ? std::clamp(op * 0.68f, 0.12f, 0.98f)
                              : std::clamp((0.52f + 0.32f * glass) * op, 0.15f, 0.98f)};
        p.card_hover = {0.92f, 0.94f, 0.98f,
                        is_solid ? std::clamp(op * 0.82f + 0.10f, 0.24f, 0.96f)
                                 : std::clamp(0.82f * op + 0.10f, 0.30f, 0.96f)};
        p.card_active = {1.0f, 1.0f, 1.0f,
                         is_solid ? std::clamp(op * 0.86f + 0.08f, 0.26f, 0.98f)
                                  : std::clamp(0.88f * op + 0.08f, 0.35f, 0.98f)};
        p.border = {0.0f, 0.0f, 0.0f, is_solid ? (0.12f + 0.05f * op) : (0.07f + 0.06f * glass)};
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
