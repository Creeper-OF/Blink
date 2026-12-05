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
    const float glass = std::clamp(cfg.glass_intensity, 0.10f, 1.0f);
    const bool is_solid = (cfg.backdrop == BackdropMode::Solid);
    const bool is_aero = (cfg.backdrop == BackdropMode::AeroGlass);
    const bool is_hollow = (cfg.backdrop == BackdropMode::HollowGlass);

    const float glass_tint_alpha = is_solid
        ? std::clamp(op * 0.92f, 0.06f, 0.98f)
        : (is_hollow
            ? std::clamp(glass * 0.20f * op, 0.03f, 0.26f)
            : (is_aero
                ? std::clamp(glass * 0.36f * op, 0.05f, 0.56f)
                : std::clamp(glass * 0.56f * op, 0.03f, 0.85f)));

    ThemePalette p{};
    p.is_dark = dark;
    p.accent = cfg.accent;
    p.accent_subtle = {cfg.accent.r, cfg.accent.g, cfg.accent.b, dark ? 0.30f : 0.20f};
    p.danger = {0.91f, 0.27f, 0.27f, 1.0f};

    if (is_aero) {
        // Windows 7 Aero Glass: crisp sky/accent-infused crystal tint + bright specular borders
        const float ar = dark ? (0.10f + cfg.accent.r * 0.22f) : (0.68f + cfg.accent.r * 0.22f);
        const float ag = dark ? (0.15f + cfg.accent.g * 0.24f) : (0.80f + cfg.accent.g * 0.16f);
        const float ab = dark ? (0.22f + cfg.accent.b * 0.28f) : (0.90f + cfg.accent.b * 0.10f);
        p.window_tint = {ar, ag, ab, glass_tint_alpha};
        p.sidebar_bg = {dark ? 0.09f : 0.86f, dark ? 0.14f : 0.92f, dark ? 0.20f : 0.98f,
                        std::clamp((0.12f + 0.24f * glass) * op, 0.08f, 0.48f)};
        p.card_bg = {dark ? 0.14f : 0.94f, dark ? 0.20f : 0.97f, dark ? 0.28f : 1.00f,
                     std::clamp((0.14f + 0.26f * glass) * op, 0.10f, 0.52f)};
        p.card_hover = {dark ? 0.26f : 0.98f, dark ? 0.38f : 0.99f, dark ? 0.52f : 1.00f,
                        std::clamp(op * 0.45f + 0.18f, 0.22f, 0.72f)};
        p.card_active = {dark ? 0.20f : 0.90f, dark ? 0.30f : 0.95f, dark ? 0.42f : 1.00f,
                         std::clamp(op * 0.48f + 0.16f, 0.22f, 0.74f)};
        p.border = {1.0f, 1.0f, 1.0f, dark ? 0.38f : 0.62f};
        p.text_primary = dark ? ColorRgba{0.98f, 0.99f, 1.00f, 1.0f} : ColorRgba{0.07f, 0.10f, 0.15f, 1.0f};
        p.text_secondary = dark ? ColorRgba{0.78f, 0.86f, 0.94f, 1.0f} : ColorRgba{0.26f, 0.33f, 0.42f, 1.0f};
        return p;
    }

    if (is_hollow) {
        // Hollow Crystal Glass: near-zero card fill so blurred backdrop shines right through carved crystal borders
        p.window_tint = dark
            ? ColorRgba{0.06f, 0.08f, 0.12f, glass_tint_alpha}
            : ColorRgba{0.94f, 0.96f, 1.00f, glass_tint_alpha};
        p.sidebar_bg = dark
            ? ColorRgba{0.08f, 0.10f, 0.14f, std::clamp(0.14f * op, 0.04f, 0.22f)}
            : ColorRgba{0.96f, 0.98f, 1.00f, std::clamp(0.18f * op, 0.05f, 0.28f)};
        p.card_bg = dark
            ? ColorRgba{0.18f, 0.22f, 0.28f, std::clamp(0.08f * op, 0.02f, 0.14f)}
            : ColorRgba{1.00f, 1.00f, 1.00f, std::clamp(0.12f * op, 0.03f, 0.20f)};
        p.card_hover = dark
            ? ColorRgba{0.34f, 0.42f, 0.56f, std::clamp(0.24f * op + 0.08f, 0.14f, 0.38f)}
            : ColorRgba{1.00f, 1.00f, 1.00f, std::clamp(0.32f * op + 0.10f, 0.18f, 0.48f)};
        p.card_active = dark
            ? ColorRgba{0.24f, 0.30f, 0.40f, std::clamp(0.22f * op + 0.08f, 0.14f, 0.36f)}
            : ColorRgba{0.95f, 0.97f, 1.00f, std::clamp(0.28f * op + 0.10f, 0.16f, 0.44f)};
        p.border = {1.0f, 1.0f, 1.0f, dark ? 0.34f : 0.68f};
        p.text_primary = dark ? ColorRgba{0.99f, 0.99f, 1.00f, 1.0f} : ColorRgba{0.06f, 0.08f, 0.12f, 1.0f};
        p.text_secondary = dark ? ColorRgba{0.80f, 0.85f, 0.92f, 1.0f} : ColorRgba{0.24f, 0.29f, 0.36f, 1.0f};
        return p;
    }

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
    case BackdropMode::AeroGlass: return L"Win7 Aero 玻璃";
    case BackdropMode::HollowGlass: return L"镂空玻璃";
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
