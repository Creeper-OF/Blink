#pragma once

#include "Blink/Core/Theme.h"

#include <string>

namespace blink::core {

enum class ViewMode : uint8_t {
    Details = 0,
    Grid = 1,
    Compact = 2
};

struct AppSettings {
    ThemeConfig theme;
    ViewMode default_view = ViewMode::Details;
    bool show_hidden = true;
    bool split_pane = false;
    float wallpaper_opacity = 0.28f;
};

std::wstring SettingsFilePath();
AppSettings LoadSettings();
bool SaveSettings(const AppSettings& settings);

} // namespace blink::core
