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
    const float op = std::clamp(cfg.surface_opacity, 0.20f, 1.0f);
    const bool is_solid = (cfg.backdrop == BackdropMode::Solid);
    const float glass_tint_alpha = is_solid ? 1.0f : (dark ? 0.14f * op : 0.18f * op);

    ThemePalette p{};
    p.is_dark = dark;
    p.accent = cfg.accent;
    p.accent_subtle = {cfg.accent.r, cfg.accent.g, cfg.accent.b, dark ? 0.22f : 0.16f};
    p.danger = {0.91f, 0.27f, 0.27f, 1.0f};

    if (dark) {
        p.window_tint = {0.09f, 0.10f, 0.12f, glass_tint_alpha};
        p.sidebar_bg = {0.11f, 0.12f, 0.14f, is_solid ? 1.0f : 0.38f * op};
        p.card_bg = {0.15f, 0.16f, 0.19f, is_solid ? 1.0f : 0.68f * op};
        p.card_hover = {0.22f, 0.24f, 0.28f, is_solid ? 1.0f : 0.82f * op};
        p.card_active = {0.19f, 0.21f, 0.25f, is_solid ? 1.0f : 0.92f * op};
        p.border = {1.0f, 1.0f, 1.0f, 0.09f};
        p.text_primary = {0.95f, 0.96f, 0.98f, 1.0f};
        p.text_secondary = {0.66f, 0.70f, 0.76f, 1.0f};
    } else {
        p.window_tint = {0.96f, 0.97f, 0.99f, glass_tint_alpha};
        p.sidebar_bg = {0.95f, 0.96f, 0.98f, is_solid ? 1.0f : 0.45f * op};
        p.card_bg = {1.0f, 1.0f, 1.0f, is_solid ? 1.0f : 0.78f * op};
        p.card_hover = {0.92f, 0.94f, 0.97f, is_solid ? 1.0f : 0.90f * op};
        p.card_active = {1.0f, 1.0f, 1.0f, is_solid ? 1.0f : 0.96f * op};
        p.border = {0.0f, 0.0f, 0.0f, 0.08f};
        p.text_primary = {0.10f, 0.12f, 0.15f, 1.0f};
        p.text_secondary = {0.38f, 0.42f, 0.48f, 1.0f};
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
