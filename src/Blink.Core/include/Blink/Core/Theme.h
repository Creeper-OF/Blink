#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

namespace blink::core {

enum class BackdropMode : uint8_t {
    Mica = 0,
    MicaAlt = 1,
    Acrylic = 2,
    Solid = 3,
    AeroGlass = 4,   // Windows 7 Aero classic crystal glass (45° reflections + glossy sheen + double rim)
    HollowGlass = 5  // Carved/hollow crystal glass (ultra-sheer cards with refractive specular edges)
};

enum class ColorMode : uint8_t {
    System = 0,
    Dark = 1,
    Light = 2
};

enum class AnimationPreset : uint8_t {
    None = 0,
    Fast = 1,
    Smooth = 2
};

struct ColorRgba {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;
};

struct ThemeConfig {
    BackdropMode backdrop = BackdropMode::MicaAlt;
    ColorMode color_mode = ColorMode::System;
    AnimationPreset animation = AnimationPreset::Smooth;
    ColorRgba accent = {0.29f, 0.62f, 1.00f, 1.0f}; // Fluent Sky Blue
    float glass_intensity = 0.65f;                  // Frosted blur / glass haze intensity (0.0..1.0)
    float surface_opacity = 0.72f;                  // Adjustable panel/window opacity (0.15..1.0)
    float corner_radius = 8.0f;
    bool compact_rows = false;
    std::wstring background_image_path;             // Optional custom wallpaper overlay
    std::unordered_map<std::wstring, std::wstring> folder_icons; // Path -> icon path or preset key
    std::wstring global_folder_icon;        // Optional global folder icon (or back plate for 2-layer sandwich)
    std::wstring global_folder_front_icon;  // Optional custom front flap overlay for 2-layer sandwich
    std::wstring global_file_icon;          // Optional global custom file icon
    std::wstring locate_badge_image;        // Optional custom top-right badge image for located target files
    bool folder_content_preview = true;     // Win11-style 2-layer sandwich folder thumbnail preview
    bool global_icon_override_custom = false; // If true, global icon overrides per-folder/file custom icons
};

struct ThemePalette {
    bool is_dark = true;
    ColorRgba window_tint;       // Drawn over DWM backdrop (alpha < 1 lets Mica/Acrylic shine through)
    ColorRgba sidebar_bg;
    ColorRgba card_bg;
    ColorRgba card_hover;
    ColorRgba card_active;
    ColorRgba border;
    ColorRgba text_primary;
    ColorRgba text_secondary;
    ColorRgba accent;
    ColorRgba accent_subtle;
    ColorRgba danger;
};

bool QuerySystemDarkMode();
ColorRgba QuerySystemAccentColor();
ThemePalette ResolvePalette(const ThemeConfig& cfg);
const wchar_t* BackdropModeLabel(BackdropMode mode);
const wchar_t* AnimationPresetLabel(AnimationPreset preset);

} // namespace blink::core
