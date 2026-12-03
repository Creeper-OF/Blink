#pragma once

#include "Blink/Core/Theme.h"

#include <string>
#include <vector>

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
    float wallpaper_opacity = 0.55f; // 0.10..1.00
    float wallpaper_clarity = 1.00f; // 1.00 = crystal sharp (0 blur), 0.00 = max blur
    bool default_fm_prompted = false;
    int close_action = 0; // 0 = ask on first close, 1 = exit directly, 2 = minimize to tray
    std::vector<std::wstring> session_tabs;
    int session_active_tab = 0;
    std::wstring session_split_right_path;
    std::vector<std::wstring> pinned_folders;
};

std::wstring SettingsFilePath();
AppSettings LoadSettings();
bool SaveSettings(const AppSettings& settings);

} // namespace blink::core
