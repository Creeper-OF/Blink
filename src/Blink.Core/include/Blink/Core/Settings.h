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

#ifndef BLINK_CORE_SORT_FIELD_DEFINED
#define BLINK_CORE_SORT_FIELD_DEFINED
enum class SortField : uint8_t {
    Name = 0,
    Modified = 1,
    Type = 2,
    Size = 3
};
#endif

// 3-tier folder view & sort preference scope (mirrors Blink-Android ViewApplyScope)
enum class ViewApplyScope : uint8_t {
    CurrentOnly = 0,          // Default: remember only for this exact folder
    CurrentAndSubfolders = 1, // Apply to this folder and all child subfolders
    GlobalDefault = 2         // Promote to global default and clear overrides
};

struct FolderViewPrefs {
    ViewMode view_mode = ViewMode::Details;
    SortField sort_field = SortField::Name;
    bool sort_asc = true;
    GroupByMode group_by = GroupByMode::None;

    bool operator==(const FolderViewPrefs& o) const noexcept {
        return view_mode == o.view_mode &&
               sort_field == o.sort_field &&
               sort_asc == o.sort_asc &&
               group_by == o.group_by;
    }
};

enum class WallpaperPauseMode : uint8_t {
    NeverPlay = 0,
    AlwaysPlay = 1,
    PauseOnOtherMaximizedOrFullscreen = 2,
    PauseOnUnfocused = 3
};

// Selectable update source channel (persisted in settings.ini as update_channel=0|1|2)
enum class UpdateChannel : uint8_t {
    GitHub = 0,       // GitHub 官方直连 (api.github.com / github.com)
    GitHubMirror = 1, // GitHub 镜像站（免代理加速多节点回退）
    OfficialSite = 2  // 官方网站 (cyucloud.cn 或自定义 update_feed_url)
};

const wchar_t* UpdateChannelDisplayName(UpdateChannel ch) noexcept;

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
    SortField default_sort_field = SortField::Name;
    bool default_sort_asc = true;
    GroupByMode group_by = GroupByMode::None;
    std::unordered_map<std::wstring, FolderViewPrefs> exact_view_overrides;
    std::unordered_map<std::wstring, FolderViewPrefs> subtree_view_overrides;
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
    bool prefer_default_fm = false;     // Remembers whether user enabled volatile Default File Manager across reboots/updates
    bool prefer_default_fm_set = false; // True once prefer_default_fm has been explicitly initialized or loaded from settings.ini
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
    UpdateChannel update_channel = UpdateChannel::GitHubMirror;
    bool full_debug_log = false;
    std::wstring ignored_update_version;
    std::wstring update_feed_url; // Optional custom Official Site URL (empty = https://www.cyucloud.cn/OFEOFAGF/Project/Blink/)
    std::unordered_map<std::string, ShortcutBinding> shortcuts;
};

// Single source of truth for all keyboard shortcuts (auto-synced to Settings -> 快捷键).
const std::vector<ShortcutActionMeta>& AllShortcutActions();
ShortcutBinding ResolveShortcut(const AppSettings& s, const char* id);
bool MatchesShortcut(const AppSettings& s, const char* id, uint32_t vk, bool ctrl, bool shift, bool alt);
std::wstring FormatShortcutText(const ShortcutBinding& b);

bool IsSidebarPlaceHidden(const AppSettings& s, const std::wstring& label);
void SetSidebarPlaceHidden(AppSettings& s, const std::wstring& label, bool hidden);

// 3-tier folder view & sort preference resolution (exact folder > longest parent subtree > global default)
std::wstring MakeLocalViewScopeKey(const std::wstring& local_dir_path);
std::wstring MakeRemoteViewScopeKey(const std::wstring& peer_key, const std::wstring& remote_dir);
bool IsViewScopeUnderPrefix(const std::wstring& key, const std::wstring& prefix) noexcept;
FolderViewPrefs GlobalFolderViewPrefs(const AppSettings& s) noexcept;
FolderViewPrefs ResolveFolderViewPrefs(const AppSettings& s, const std::wstring& scope_key, bool is_recycle_bin = false);
bool HasCustomFolderViewOverride(const AppSettings& s, const std::wstring& scope_key);
void ApplyFolderViewPrefs(AppSettings& s, const std::wstring& scope_key, const FolderViewPrefs& prefs, ViewApplyScope scope);
void ResetFolderViewOverride(AppSettings& s, const std::wstring& scope_key);

std::wstring DefaultRemoteFileCacheDir();
std::wstring ResolveRemoteFileCacheDir(const AppSettings& s);
std::wstring SettingsFilePath();
AppSettings LoadSettings();
bool SaveSettings(const AppSettings& settings);

} // namespace blink::core
