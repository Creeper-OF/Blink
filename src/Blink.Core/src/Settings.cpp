#include "Blink/Core/Settings.h"

#include <algorithm>
#include <cstdio>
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

} // namespace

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
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const std::string v = line.substr(eq + 1);

        try {
            if (k == "backdrop") {
                const int val = std::clamp(std::stoi(v), 0, 3);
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
            } else if (k == "wallpaper_path") {
                s.theme.background_image_path = Utf8ToWide(v);
            } else if (k == "default_view") {
                const int val = std::clamp(std::stoi(v), 0, 2);
                s.default_view = static_cast<ViewMode>(val);
            } else if (k == "show_hidden") {
                s.show_hidden = (v != "0");
            } else if (k == "split_pane") {
                s.split_pane = (v == "1");
            } else if (k == "default_fm_prompted") {
                s.default_fm_prompted = (v == "1");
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
                if (!pf.empty() && s.pinned_folders.size() < 12) {
                    s.pinned_folders.push_back(pf);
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
    out << "wallpaper_path=" << WideToUtf8(s.theme.background_image_path) << "\n";
    out << "default_view=" << static_cast<int>(s.default_view) << "\n";
    out << "show_hidden=" << (s.show_hidden ? 1 : 0) << "\n";
    out << "split_pane=" << (s.split_pane ? 1 : 0) << "\n";
    out << "default_fm_prompted=" << (s.default_fm_prompted ? 1 : 0) << "\n";
    out << "close_action=" << s.close_action << "\n";
    out << "session_active_tab=" << s.session_active_tab << "\n";
    out << "session_split_right=" << WideToUtf8(s.session_split_right_path) << "\n";
    for (const auto& t : s.session_tabs) {
        out << "session_tab=" << WideToUtf8(t) << "\n";
    }
    for (const auto& pf : s.pinned_folders) {
        out << "pinned_folder=" << WideToUtf8(pf) << "\n";
    }
    for (const auto& [fpath, icon_val] : s.theme.folder_icons) {
        out << "folder_icon:" << WideToUtf8(fpath) << "=" << WideToUtf8(icon_val) << "\n";
    }
    return out.good();
}

} // namespace blink::core
