#pragma once

#include "Blink/Core/Theme.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace blink::core {

enum class ViewMode : uint8_t {
    Details = 0,
    Grid = 1,
    Compact = 2,
    PhotoWall = 3
};

enum class GroupByMode : uint8_t {
    None = 0,
    ModifiedDate = 1,
    FileType = 2,
    FileSize = 3,
    NameInitial = 4
};

enum class WallpaperPauseMode : uint8_t {
    NeverPlay = 0,
    AlwaysPlay = 1,
    PauseOnOtherMaximizedOrFullscreen = 2,
    PauseOnUnfocused = 3
};

struct ShortcutBinding {
    uint32_t vk = 0;
    bool ctrl = false;
    bool shift = false;
    bool alt = false;

    bool operator==(const ShortcutBinding& o) const noexcept {
        return vk == o.vk && ctrl == o.ctrl && shift == o.shift && alt == o.alt;
    }
};

struct ShortcutActionMeta {
    const char* id;
    const wchar_t* label;
    ShortcutBinding def;
};

struct AppSettings {
    ThemeConfig theme;
    ViewMode default_view = ViewMode::Details;
    GroupByMode group_by = GroupByMode::None;
    bool show_folder_sizes = true;
    bool show_hidden = true;
    bool split_pane = false;
    float wallpaper_opacity = 0.55f; // 0.10..1.00
    float wallpaper_clarity = 1.00f; // 1.00 = crystal sharp (0 blur), 0.00 = max blur
    bool wallpaper_video_audio = false; // Default muted for video wallpaper
    WallpaperPauseMode wallpaper_pause_mode = WallpaperPauseMode::PauseOnOtherMaximizedOrFullscreen;
    int wallpaper_fps = 120;         // 10..native_fps (>= native_fps uses DComp zero-redraw hardware direct-out)
    float sidebar_width = 224.0f;    // 180.0..460.0 (resizable left sidebar width in DIPs)
    float view_zoom = 1.00f;         // 0.75..1.60 (Ctrl+Wheel view zoom)
    bool ctrl_wheel_zoom = true;     // Ctrl + Wheel zooms grid/list view
    bool shift_wheel_view = true;    // Shift + Wheel cycles Details / Grid / Compact
    bool default_fm_prompted = false;
    int close_action = 0; // 0 = ask on first close, 1 = exit directly, 2 = minimize to tray
    std::vector<std::wstring> session_tabs;
    int session_active_tab = 0;
    std::wstring session_split_right_path;
    std::vector<std::wstring> pinned_folders;
    std::vector<std::wstring> hidden_places; // Sidebar quick places hidden by user (e.g. L"音乐", L"视频")
    std::wstring remote_cache_dir;   // Empty = default %LOCALAPPDATA%\BlinkV2\remote_file_cache
    int remote_cache_days = 3;       // 1..7 days retention for small remote files
    int remote_cache_max_mb = 50;    // Only cache remote files <= this size (MB)
    bool global_summon_enabled = true;
    ShortcutBinding global_summon_hotkey = {'E', false, true, true}; // Default: Alt+Shift+E (conflict-free with Windows & media players)
    bool quick_search_enabled = true;
    ShortcutBinding quick_search_hotkey = {0x20 /*VK_SPACE*/, false, false, true}; // Default: Alt+Space (Wox-style instant launcher)
    uint32_t detail_columns_mask = 0x07u; // bit0=修改日期, bit1=类型, bit2=大小, bit3=创建时间, bit4=扩展名, bit5=属性
    std::unordered_map<std::wstring, std::wstring> auto_mount_remotes; // profile_name -> preferred drive letter (e.g. L"Z:")
    std::vector<std::wstring> place_order;
    std::vector<std::wstring> drive_order;
    std::vector<std::wstring> remote_order;
    bool auto_check_update = true;
    bool full_debug_log = false;
    std::wstring ignored_update_version;
    std::wstring update_feed_url; // Optional custom Nginx latest.json URL (empty = GitHub Releases)
    std::unordered_map<std::string, ShortcutBinding> shortcuts;
};

// Single source of truth for all keyboard shortcuts (auto-synced to Settings -> 快捷键).
const std::vector<ShortcutActionMeta>& AllShortcutActions();
ShortcutBinding ResolveShortcut(const AppSettings& s, const char* id);
bool MatchesShortcut(const AppSettings& s, const char* id, uint32_t vk, bool ctrl, bool shift, bool alt);
std::wstring FormatShortcutText(const ShortcutBinding& b);

bool IsSidebarPlaceHidden(const AppSettings& s, const std::wstring& label);
void SetSidebarPlaceHidden(AppSettings& s, const std::wstring& label, bool hidden);

std::wstring DefaultRemoteFileCacheDir();
std::wstring ResolveRemoteFileCacheDir(const AppSettings& s);
std::wstring SettingsFilePath();
AppSettings LoadSettings();
bool SaveSettings(const AppSettings& settings);

} // namespace blink::core
