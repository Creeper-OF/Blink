#include "Blink/Core/Settings.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <shlobj.h>
#include <sstream>
#include <windows.h>

namespace blink::core {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                        nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                        out.data(), len);
    return out;
}

std::wstring LowerScopeStr(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch >= 0x80) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
    }
    return s;
}

bool ParseFolderViewPrefsValue(const std::string& raw, FolderViewPrefs& out) {
    int vm = 0, sf = 0, asc = 1, gb = 0;
    if (sscanf_s(raw.c_str(), "%d,%d,%d,%d", &vm, &sf, &asc, &gb) != 4) {
        return false;
    }
    out.view_mode = static_cast<ViewMode>(std::clamp(vm, 0, 3));
    out.sort_field = static_cast<SortField>(std::clamp(sf, 0, 3));
    out.sort_asc = (asc != 0);
    out.group_by = static_cast<GroupByMode>(std::clamp(gb, 0, 4));
    return true;
}

std::wstring VkToDisplayName(uint32_t vk) {
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    switch (vk) {
        case VK_SPACE: return L"Space";
        case VK_RETURN: return L"Enter";
        case VK_BACK: return L"Backspace";
        case VK_DELETE: return L"Del";
        case VK_TAB: return L"Tab";
        case VK_ESCAPE: return L"Esc";
        case VK_OEM_5: return L"\\";
        case VK_OEM_PLUS: return L"+";
        case VK_OEM_MINUS: return L"-";
        case VK_UP: return L"↑";
        case VK_DOWN: return L"↓";
        case VK_LEFT: return L"←";
        case VK_RIGHT: return L"→";
        default: {
            const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
            wchar_t buf[32]{};
            if (sc != 0 && GetKeyNameTextW(static_cast<LONG>(sc << 16), buf, static_cast<int>(std::size(buf))) > 0) {
                return buf;
            }
            return L"Key(" + std::to_wstring(vk) + L")";
        }
    }
}

} // namespace

const wchar_t* UpdateChannelDisplayName(UpdateChannel ch) noexcept {
    switch (ch) {
        case UpdateChannel::GitHub: return L"GitHub 官方";
        case UpdateChannel::GitHubMirror: return L"GitHub 镜像站";
        case UpdateChannel::OfficialSite: return L"官方网站";
        default: return L"GitHub 镜像站";
    }
}

const std::vector<ShortcutActionMeta>& AllShortcutActions() {
    static const std::vector<ShortcutActionMeta> kActions = {
        {"address_bar",   L"聚焦地址栏",       {'L', true, false, false}},
        {"filter",        L"筛选当前目录",     {'F', true, false, false}},
        {"global_search", L"全盘秒搜 (BLK6)",  {'K', true, false, false}},
        {"quick_search",  L"呼出 Blink 瞬搜浮窗", {VK_SPACE, false, false, true}},
        {"command_palette", L"打开命令面板",      {'K', true, true, false}},
        {"new_folder",    L"新建文件夹",       {'N', true, true, false}},
        {"rename",        L"重命名选中项",     {VK_F2, false, false, false}},
        {"delete_item",   L"删除（移入回收站）",{VK_DELETE, false, false, false}},
        {"quick_preview", L"开关快速预览",     {VK_SPACE, false, false, false}},
        {"refresh",       L"刷新当前目录",     {VK_F5, false, false, false}},
        {"split_pane",    L"切换左右分屏",     {VK_F3, false, false, false}},
        {"new_tab",       L"新建标签页",       {'T', true, false, false}},
        {"close_tab",     L"关闭当前标签页",   {'W', true, false, false}},
        {"reopen_tab",    L"重新打开已关闭标签页", {'T', true, true, false}},
        {"new_window",    L"打开新窗口",       {'N', true, false, false}},
        {"go_up",         L"返回上一级目录",   {VK_BACK, false, false, false}},
        {"select_all",    L"全选当前列表",     {'A', true, false, false}},
        {"copy",          L"复制选中项",       {'C', true, false, false}},
        {"cut",           L"剪切选中项",       {'X', true, false, false}},
        {"paste",         L"粘贴到当前目录（支持截图/文本落盘）", {'V', true, false, false}},
        {"paste_as_text", L"将剪贴板文本存为 TXT 文件", {'V', true, true, false}},
        {"undo",          L"撤销文件操作",     {'Z', true, false, false}},
        {"redo",          L"重做文件操作",     {'Y', true, false, false}},
        {"zoom_reset",    L"重置视图缩放 100%",{'0', true, false, false}},
    };
    return kActions;
}

ShortcutBinding ResolveShortcut(const AppSettings& s, const char* id) {
    if (!id) return {};
    const auto it = s.shortcuts.find(id);
    if (it != s.shortcuts.end() && it->second.vk != 0) {
        return it->second;
    }
    for (const auto& meta : AllShortcutActions()) {
        if (std::string(meta.id) == id) return meta.def;
    }
    return {};
}

bool MatchesShortcut(const AppSettings& s, const char* id, uint32_t vk, bool ctrl, bool shift, bool alt) {
    const ShortcutBinding b = ResolveShortcut(s, id);
    if (b.vk == 0) return false;
    return b.vk == vk && b.ctrl == ctrl && b.shift == shift && b.alt == alt;
}

std::wstring FormatShortcutText(const ShortcutBinding& b) {
    if (b.vk == 0) return L"未绑定";
    std::wstring out;
    if (b.ctrl) out += L"Ctrl+";
    if (b.alt) out += L"Alt+";
    if (b.shift) out += L"Shift+";
    out += VkToDisplayName(b.vk);
    return out;
}

bool IsSidebarPlaceHidden(const AppSettings& s, const std::wstring& label) {
    for (const auto& h : s.hidden_places) {
        if (h == label) return true;
    }
    return false;
}

void SetSidebarPlaceHidden(AppSettings& s, const std::wstring& label, bool hidden) {
    if (label.empty() || label == L"主页与磁盘") return;
    s.hidden_places.erase(std::remove(s.hidden_places.begin(), s.hidden_places.end(), label),
                          s.hidden_places.end());
    if (hidden) s.hidden_places.push_back(label);
}

std::wstring MakeLocalViewScopeKey(const std::wstring& local_dir_path) {
    std::wstring p = local_dir_path;
    while (!p.empty() && (p.front() == L' ' || p.front() == L'"')) p.erase(p.begin());
    while (!p.empty() && (p.back() == L' ' || p.back() == L'"')) p.pop_back();
    if (p.empty()) return {};

    const std::wstring low_raw = LowerScopeStr(p);
    if (low_raw == L"shell:recyclebinfolder" || low_raw == L"blink://recycle-bin" ||
        low_raw == L"回收站" || low_raw == L"recyclebin" ||
        low_raw == L"::{645ff040-5081-101b-9f08-00aa002f954e}") {
        return L"special:recycle_bin";
    }

    std::wstring norm;
    norm.reserve(low_raw.size() + 2);
    for (size_t i = 0; i < low_raw.size(); ++i) {
        wchar_t ch = (low_raw[i] == L'\\') ? L'/' : low_raw[i];
        // Collapse consecutive slashes except leading UNC "//"
        if (ch == L'/' && !norm.empty() && norm.back() == L'/' && norm.size() > 1) {
            continue;
        }
        norm.push_back(ch);
    }
    if (norm.size() == 2 && norm[1] == L':') {
        norm.push_back(L'/');
    }
    while (norm.size() > 3 && norm.back() == L'/') {
        norm.pop_back();
    }
    return L"local:" + norm;
}

std::wstring MakeRemoteViewScopeKey(const std::wstring& peer_key, const std::wstring& remote_dir) {
    if (peer_key.empty()) return {};
    const std::wstring low_peer = LowerScopeStr(peer_key);

    std::wstring r = remote_dir.empty() ? L"/" : remote_dir;
    std::wstring norm;
    norm.reserve(r.size() + 2);
    for (wchar_t ch : r) {
        if (ch == L'\\') ch = L'/';
        if (ch == L'/' && !norm.empty() && norm.back() == L'/') continue;
        norm.push_back(ch);
    }
    if (norm.empty() || norm.front() != L'/') {
        norm.insert(norm.begin(), L'/');
    }
    while (norm.size() > 1 && norm.back() == L'/') {
        norm.pop_back();
    }
    return L"remote:" + low_peer + L"|" + LowerScopeStr(norm);
}

bool IsViewScopeUnderPrefix(const std::wstring& key, const std::wstring& prefix) noexcept {
    if (key.empty() || prefix.empty()) return false;
    if (key == prefix) return true;
    if (prefix.back() == L'/') {
        return key.size() > prefix.size() && key.starts_with(prefix);
    }
    return key.size() > prefix.size() &&
           key.starts_with(prefix) &&
           (key[prefix.size()] == L'/' || key[prefix.size()] == L'|');
}

FolderViewPrefs GlobalFolderViewPrefs(const AppSettings& s) noexcept {
    return FolderViewPrefs{
        s.default_view,
        s.default_sort_field,
        s.default_sort_asc,
        s.group_by
    };
}

FolderViewPrefs ResolveFolderViewPrefs(const AppSettings& s, const std::wstring& scope_key, bool is_recycle_bin) {
    if (!scope_key.empty()) {
        const auto exact_it = s.exact_view_overrides.find(scope_key);
        if (exact_it != s.exact_view_overrides.end()) {
            return exact_it->second;
        }
        size_t best_len = 0;
        const FolderViewPrefs* best_prefs = nullptr;
        for (const auto& [prefix, prefs] : s.subtree_view_overrides) {
            if (IsViewScopeUnderPrefix(scope_key, prefix) && prefix.size() >= best_len) {
                best_len = prefix.size();
                best_prefs = &prefs;
            }
        }
        if (best_prefs) {
            return *best_prefs;
        }
    }
    if (is_recycle_bin || scope_key == L"special:recycle_bin") {
        return FolderViewPrefs{
            s.default_view,
            SortField::Modified,
            false,
            GroupByMode::None
        };
    }
    return GlobalFolderViewPrefs(s);
}

bool HasCustomFolderViewOverride(const AppSettings& s, const std::wstring& scope_key) {
    if (scope_key.empty()) return false;
    if (s.exact_view_overrides.find(scope_key) != s.exact_view_overrides.end()) return true;
    for (const auto& [prefix, _] : s.subtree_view_overrides) {
        if (IsViewScopeUnderPrefix(scope_key, prefix)) return true;
    }
    return false;
}

void ApplyFolderViewPrefs(AppSettings& s, const std::wstring& scope_key,
                          const FolderViewPrefs& prefs, ViewApplyScope scope) {
    constexpr size_t kMaxOverrides = 256;
    if (scope == ViewApplyScope::GlobalDefault || scope_key.empty()) {
        s.default_view = prefs.view_mode;
        s.default_sort_field = prefs.sort_field;
        s.default_sort_asc = prefs.sort_asc;
        s.group_by = prefs.group_by;
        if (scope == ViewApplyScope::GlobalDefault) {
            s.exact_view_overrides.clear();
            s.subtree_view_overrides.clear();
        }
        return;
    }

    if (scope == ViewApplyScope::CurrentAndSubfolders) {
        for (auto it = s.exact_view_overrides.begin(); it != s.exact_view_overrides.end(); ) {
            if (IsViewScopeUnderPrefix(it->first, scope_key)) it = s.exact_view_overrides.erase(it);
            else ++it;
        }
        for (auto it = s.subtree_view_overrides.begin(); it != s.subtree_view_overrides.end(); ) {
            if (IsViewScopeUnderPrefix(it->first, scope_key)) it = s.subtree_view_overrides.erase(it);
            else ++it;
        }
        if (s.subtree_view_overrides.size() >= kMaxOverrides) {
            s.subtree_view_overrides.erase(s.subtree_view_overrides.begin());
        }
        s.subtree_view_overrides[scope_key] = prefs;
        return;
    }

    // ViewApplyScope::CurrentOnly
    if (s.exact_view_overrides.find(scope_key) == s.exact_view_overrides.end() &&
        s.exact_view_overrides.size() >= kMaxOverrides) {
        s.exact_view_overrides.erase(s.exact_view_overrides.begin());
    }
    s.exact_view_overrides[scope_key] = prefs;
}

void ResetFolderViewOverride(AppSettings& s, const std::wstring& scope_key) {
    if (scope_key.empty()) return;
    s.exact_view_overrides.erase(scope_key);
    s.subtree_view_overrides.erase(scope_key);
}

std::wstring DefaultRemoteFileCacheDir() {
    PWSTR local_app_data = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data)) &&
        local_app_data) {
        dir = local_app_data;
        CoTaskMemFree(local_app_data);
    } else {
        dir = L".";
    }
    dir += L"\\BlinkV2\\remote_file_cache";
    return dir;
}

std::wstring ResolveRemoteFileCacheDir(const AppSettings& s) {
    return s.remote_cache_dir.empty() ? DefaultRemoteFileCacheDir() : s.remote_cache_dir;
}

std::wstring SettingsFilePath() {
    PWSTR local_app_data = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data)) &&
        local_app_data) {
        dir = local_app_data;
        CoTaskMemFree(local_app_data);
    } else {
        dir = L".";
    }
    dir += L"\\BlinkV2";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\settings.ini";
}

AppSettings LoadSettings() {
    AppSettings s;
    s.theme.accent = QuerySystemAccentColor();

    std::ifstream in(SettingsFilePath(), std::ios::binary);
    if (!in) return s;

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;

        // Scoped folder view override keys can contain '=' in directory names (e.g. "ttl=63d"),
        // whereas their serialized value "<view>,<sort>,<asc>,<group>" never contains '='.
        if (line.rfind("view_exact:", 0) == 0 || line.rfind("view_subtree:", 0) == 0) {
            const bool is_sub = (line.rfind("view_subtree:", 0) == 0);
            const size_t prefix_len = is_sub ? 13 : 11;
            const size_t req = line.rfind('=');
            if (req != std::string::npos && req > prefix_len) {
                const std::wstring skey = Utf8ToWide(line.substr(prefix_len, req - prefix_len));
                FolderViewPrefs fp{};
                if (!skey.empty() && ParseFolderViewPrefsValue(line.substr(req + 1), fp)) {
                    auto& dst = is_sub ? s.subtree_view_overrides : s.exact_view_overrides;
                    if (dst.size() < 256) dst[skey] = fp;
                }
            }
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);

        try {
            if (k == "backdrop") {
                const int val = std::clamp(std::stoi(v), 0, 5);
                s.theme.backdrop = static_cast<BackdropMode>(val);
            } else if (k == "color_mode") {
                const int val = std::clamp(std::stoi(v), 0, 2);
                s.theme.color_mode = static_cast<ColorMode>(val);
            } else if (k == "animation") {
                const int val = std::clamp(std::stoi(v), 0, 2);
                s.theme.animation = static_cast<AnimationPreset>(val);
            } else if (k == "accent_r") {
                s.theme.accent.r = std::clamp(std::stof(v), 0.0f, 1.0f);
            } else if (k == "accent_g") {
                s.theme.accent.g = std::clamp(std::stof(v), 0.0f, 1.0f);
            } else if (k == "accent_b") {
                s.theme.accent.b = std::clamp(std::stof(v), 0.0f, 1.0f);
            } else if (k == "glass_intensity") {
                s.theme.glass_intensity = std::clamp(std::stof(v), 0.10f, 1.0f);
            } else if (k == "surface_opacity") {
                s.theme.surface_opacity = std::clamp(std::stof(v), 0.10f, 1.0f);
            } else if (k == "wallpaper_opacity") {
                s.wallpaper_opacity = std::clamp(std::stof(v), 0.10f, 1.0f);
            } else if (k == "wallpaper_clarity") {
                s.wallpaper_clarity = std::clamp(std::stof(v), 0.0f, 1.0f);
            } else if (k == "wallpaper_video_audio") {
                s.wallpaper_video_audio = (v == "1");
            } else if (k == "wallpaper_pause_mode") {
                s.wallpaper_pause_mode = static_cast<WallpaperPauseMode>(std::clamp(std::stoi(v), 0, 3));
            } else if (k == "wallpaper_fps") {
                s.wallpaper_fps = std::clamp(std::stoi(v), 10, 120);
            } else if (k == "view_zoom") {
                s.view_zoom = std::clamp(std::stof(v), 0.75f, 1.60f);
            } else if (k == "ctrl_wheel_zoom") {
                s.ctrl_wheel_zoom = (v != "0");
            } else if (k == "shift_wheel_view") {
                s.shift_wheel_view = (v != "0");
            } else if (k == "wallpaper_path") {
                s.theme.background_image_path = Utf8ToWide(v);
            } else if (k == "global_folder_icon") {
                s.theme.global_folder_icon = Utf8ToWide(v);
            } else if (k == "global_folder_front_icon") {
                s.theme.global_folder_front_icon = Utf8ToWide(v);
            } else if (k == "global_file_icon") {
                s.theme.global_file_icon = Utf8ToWide(v);
            } else if (k == "locate_badge_image") {
                s.theme.locate_badge_image = Utf8ToWide(v);
            } else if (k == "folder_content_preview") {
                s.theme.folder_content_preview = (v != "0");
            } else if (k == "global_icon_override_custom") {
                s.theme.global_icon_override_custom = (v != "0");
            } else if (k == "default_view") {
                const int val = std::clamp(std::stoi(v), 0, 3);
                s.default_view = static_cast<ViewMode>(val);
            } else if (k == "default_sort_field") {
                const int val = std::clamp(std::stoi(v), 0, 3);
                s.default_sort_field = static_cast<SortField>(val);
            } else if (k == "default_sort_asc") {
                s.default_sort_asc = (v != "0");
            } else if (k == "group_by") {
                const int val = std::clamp(std::stoi(v), 0, 4);
                s.group_by = static_cast<GroupByMode>(val);
            } else if (k == "show_folder_sizes") {
                s.show_folder_sizes = (v != "0");
            } else if (k == "show_hidden") {
                s.show_hidden = (v != "0");
            } else if (k == "split_pane") {
                s.split_pane = (v == "1");
            } else if (k == "default_fm_prompted") {
                s.default_fm_prompted = (v == "1");
            } else if (k == "prefer_default_fm") {
                s.prefer_default_fm = (v == "1");
                s.prefer_default_fm_set = true;
            } else if (k == "close_action") {
                s.close_action = std::clamp(std::stoi(v), 0, 2);
            } else if (k == "session_active_tab") {
                s.session_active_tab = std::max(0, std::stoi(v));
            } else if (k == "session_split_right") {
                s.session_split_right_path = Utf8ToWide(v);
            } else if (k == "session_tab") {
                if (s.session_tabs.size() < 10) {
                    s.session_tabs.push_back(Utf8ToWide(v));
                }
            } else if (k == "pinned_folder") {
                const std::wstring pf = Utf8ToWide(v);
                if (!pf.empty() && s.pinned_folders.size() < 16) {
                    s.pinned_folders.push_back(pf);
                }
            } else if (k == "hidden_place") {
                const std::wstring hp = Utf8ToWide(v);
                if (!hp.empty() && hp != L"主页与磁盘") {
                    SetSidebarPlaceHidden(s, hp, true);
                }
            } else if (k == "remote_cache_dir") {
                s.remote_cache_dir = Utf8ToWide(v);
            } else if (k == "remote_cache_days") {
                s.remote_cache_days = std::clamp(std::stoi(v), 1, 7);
            } else if (k == "remote_cache_max_mb") {
                s.remote_cache_max_mb = std::clamp(std::stoi(v), 5, 500);
            } else if (k == "global_summon_enabled") {
                s.global_summon_enabled = (v != "0");
            } else if (k == "global_summon_hotkey") {
                int c = 0, sh = 0, a = 0;
                unsigned int vk = 0;
                if (sscanf_s(v.c_str(), "%d,%d,%d,%u", &c, &sh, &a, &vk) == 4 && vk > 0 && (c || sh || a)) {
                    s.global_summon_hotkey = {static_cast<uint32_t>(vk), c != 0, sh != 0, a != 0};
                }
            } else if (k == "quick_search_enabled") {
                s.quick_search_enabled = (v != "0");
            } else if (k == "quick_search_hotkey") {
                int c = 0, sh = 0, a = 0;
                unsigned int vk = 0;
                if (sscanf_s(v.c_str(), "%d,%d,%d,%u", &c, &sh, &a, &vk) == 4 && vk > 0 && (c || sh || a)) {
                    s.quick_search_hotkey = {static_cast<uint32_t>(vk), c != 0, sh != 0, a != 0};
                }
            } else if (k == "sidebar_width") {
                s.sidebar_width = std::clamp(std::stof(v), 180.0f, 460.0f);
            } else if (k == "detail_columns_mask") {
                s.detail_columns_mask = static_cast<uint32_t>(std::stoul(v)) & 0x3Fu;
            } else if (k == "place_order") {
                const std::wstring pv = Utf8ToWide(v);
                if (!pv.empty()) s.place_order.push_back(pv);
            } else if (k == "drive_order") {
                const std::wstring dv = Utf8ToWide(v);
                if (!dv.empty()) s.drive_order.push_back(dv);
            } else if (k == "remote_order") {
                const std::wstring rv = Utf8ToWide(v);
                if (!rv.empty()) s.remote_order.push_back(rv);
            } else if (k == "auto_check_update") {
                s.auto_check_update = (v != "0");
            } else if (k == "update_channel") {
                const int val = std::clamp(std::stoi(v), 0, 2);
                s.update_channel = static_cast<UpdateChannel>(val);
            } else if (k == "full_debug_log") {
                s.full_debug_log = (v != "0");
            } else if (k == "ignored_update_version") {
                s.ignored_update_version = Utf8ToWide(v);
            } else if (k == "update_feed_url") {
                s.update_feed_url = Utf8ToWide(v);
            } else if (k.rfind("auto_mount:", 0) == 0) {
                const std::wstring pname = Utf8ToWide(k.substr(11));
                const std::wstring drv = Utf8ToWide(v);
                if (!pname.empty()) s.auto_mount_remotes[pname] = drv;
            } else if (k.rfind("shortcut:", 0) == 0) {
                const std::string id = k.substr(9);
                int c = 0, sh = 0, a = 0;
                unsigned int vk = 0;
                if (!id.empty() && sscanf_s(v.c_str(), "%d,%d,%d,%u", &c, &sh, &a, &vk) == 4 && vk > 0) {
                    s.shortcuts[id] = {static_cast<uint32_t>(vk), c != 0, sh != 0, a != 0};
                }
            } else if (k.rfind("folder_icon:", 0) == 0) {
                const std::wstring fpath = Utf8ToWide(k.substr(12));
                const std::wstring icon_val = Utf8ToWide(v);
                if (!fpath.empty() && !icon_val.empty()) {
                    s.theme.folder_icons[fpath] = icon_val;
                }
            }
        } catch (...) {
            // Ignore malformed individual lines without failing startup.
        }
    }
    return s;
}

bool SaveSettings(const AppSettings& s) {
    const std::wstring path = SettingsFilePath();
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;

    out << "# Blink v2 Settings\n";
    out << "backdrop=" << static_cast<int>(s.theme.backdrop) << "\n";
    out << "color_mode=" << static_cast<int>(s.theme.color_mode) << "\n";
    out << "animation=" << static_cast<int>(s.theme.animation) << "\n";
    out << "accent_r=" << s.theme.accent.r << "\n";
    out << "accent_g=" << s.theme.accent.g << "\n";
    out << "accent_b=" << s.theme.accent.b << "\n";
    out << "glass_intensity=" << s.theme.glass_intensity << "\n";
    out << "surface_opacity=" << s.theme.surface_opacity << "\n";
    out << "wallpaper_opacity=" << s.wallpaper_opacity << "\n";
    out << "wallpaper_clarity=" << s.wallpaper_clarity << "\n";
    out << "wallpaper_video_audio=" << (s.wallpaper_video_audio ? 1 : 0) << "\n";
    out << "wallpaper_pause_mode=" << static_cast<int>(s.wallpaper_pause_mode) << "\n";
    out << "wallpaper_fps=" << std::clamp(s.wallpaper_fps, 10, 120) << "\n";
    out << "view_zoom=" << s.view_zoom << "\n";
    out << "ctrl_wheel_zoom=" << (s.ctrl_wheel_zoom ? 1 : 0) << "\n";
    out << "shift_wheel_view=" << (s.shift_wheel_view ? 1 : 0) << "\n";
    out << "wallpaper_path=" << WideToUtf8(s.theme.background_image_path) << "\n";
    out << "global_folder_icon=" << WideToUtf8(s.theme.global_folder_icon) << "\n";
    out << "global_folder_front_icon=" << WideToUtf8(s.theme.global_folder_front_icon) << "\n";
    out << "global_file_icon=" << WideToUtf8(s.theme.global_file_icon) << "\n";
    out << "locate_badge_image=" << WideToUtf8(s.theme.locate_badge_image) << "\n";
    out << "folder_content_preview=" << (s.theme.folder_content_preview ? 1 : 0) << "\n";
    out << "global_icon_override_custom=" << (s.theme.global_icon_override_custom ? 1 : 0) << "\n";
    out << "default_view=" << static_cast<int>(s.default_view) << "\n";
    out << "default_sort_field=" << static_cast<int>(s.default_sort_field) << "\n";
    out << "default_sort_asc=" << (s.default_sort_asc ? 1 : 0) << "\n";
    out << "group_by=" << static_cast<int>(s.group_by) << "\n";
    out << "show_folder_sizes=" << (s.show_folder_sizes ? 1 : 0) << "\n";
    out << "show_hidden=" << (s.show_hidden ? 1 : 0) << "\n";
    out << "split_pane=" << (s.split_pane ? 1 : 0) << "\n";
    out << "default_fm_prompted=" << (s.default_fm_prompted ? 1 : 0) << "\n";
    if (s.prefer_default_fm_set) {
        out << "prefer_default_fm=" << (s.prefer_default_fm ? 1 : 0) << "\n";
    }
    out << "close_action=" << s.close_action << "\n";
    out << "session_active_tab=" << s.session_active_tab << "\n";
    out << "session_split_right=" << WideToUtf8(s.session_split_right_path) << "\n";
    for (const auto& t : s.session_tabs) {
        out << "session_tab=" << WideToUtf8(t) << "\n";
    }
    for (const auto& pf : s.pinned_folders) {
        out << "pinned_folder=" << WideToUtf8(pf) << "\n";
    }
    for (const auto& hp : s.hidden_places) {
        out << "hidden_place=" << WideToUtf8(hp) << "\n";
    }
    out << "remote_cache_dir=" << WideToUtf8(s.remote_cache_dir) << "\n";
    out << "remote_cache_days=" << s.remote_cache_days << "\n";
    out << "remote_cache_max_mb=" << s.remote_cache_max_mb << "\n";
    out << "global_summon_enabled=" << (s.global_summon_enabled ? 1 : 0) << "\n";
    out << "global_summon_hotkey=" << (s.global_summon_hotkey.ctrl ? 1 : 0) << ","
        << (s.global_summon_hotkey.shift ? 1 : 0) << ","
        << (s.global_summon_hotkey.alt ? 1 : 0) << ","
        << s.global_summon_hotkey.vk << "\n";
    out << "quick_search_enabled=" << (s.quick_search_enabled ? 1 : 0) << "\n";
    out << "quick_search_hotkey=" << (s.quick_search_hotkey.ctrl ? 1 : 0) << ","
        << (s.quick_search_hotkey.shift ? 1 : 0) << ","
        << (s.quick_search_hotkey.alt ? 1 : 0) << ","
        << s.quick_search_hotkey.vk << "\n";
    out << "sidebar_width=" << s.sidebar_width << "\n";
    out << "detail_columns_mask=" << s.detail_columns_mask << "\n";
    out << "auto_check_update=" << (s.auto_check_update ? 1 : 0) << "\n";
    out << "update_channel=" << static_cast<int>(s.update_channel) << "\n";
    out << "full_debug_log=" << (s.full_debug_log ? 1 : 0) << "\n";
    out << "ignored_update_version=" << WideToUtf8(s.ignored_update_version) << "\n";
    out << "update_feed_url=" << WideToUtf8(s.update_feed_url) << "\n";
    for (const auto& po : s.place_order) out << "place_order=" << WideToUtf8(po) << "\n";
    for (const auto& dord : s.drive_order) out << "drive_order=" << WideToUtf8(dord) << "\n";
    for (const auto& ro : s.remote_order) out << "remote_order=" << WideToUtf8(ro) << "\n";
    for (const auto& [pname, drv] : s.auto_mount_remotes) {
        out << "auto_mount:" << WideToUtf8(pname) << "=" << WideToUtf8(drv) << "\n";
    }
    for (const auto& [id, b] : s.shortcuts) {
        out << "shortcut:" << id << "=" << (b.ctrl ? 1 : 0) << "," << (b.shift ? 1 : 0)
            << "," << (b.alt ? 1 : 0) << "," << b.vk << "\n";
    }
    for (const auto& [fpath, icon_val] : s.theme.folder_icons) {
        out << "folder_icon:" << WideToUtf8(fpath) << "=" << WideToUtf8(icon_val) << "\n";
    }
    for (const auto& [skey, fp] : s.exact_view_overrides) {
        out << "view_exact:" << WideToUtf8(skey) << "="
            << static_cast<int>(fp.view_mode) << ","
            << static_cast<int>(fp.sort_field) << ","
            << (fp.sort_asc ? 1 : 0) << ","
            << static_cast<int>(fp.group_by) << "\n";
    }
    for (const auto& [skey, fp] : s.subtree_view_overrides) {
        out << "view_subtree:" << WideToUtf8(skey) << "="
            << static_cast<int>(fp.view_mode) << ","
            << static_cast<int>(fp.sort_field) << ","
            << (fp.sort_asc ? 1 : 0) << ","
            << static_cast<int>(fp.group_by) << "\n";
    }
    return out.good();
}

} // namespace blink::core
