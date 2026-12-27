#pragma once

#include "Updater.h"
#include "Blink/Core/Settings.h"
#include "Blink/Core/Theme.h"

#include <functional>
#include <string>
#include <windows.h>

namespace blink::app {

struct SettingsDialogCallbacks {
    std::function<void()> on_open_appearance;
    std::function<void()> on_open_share_center;
    std::function<void()> on_rebuild_index;
    std::function<void()> on_check_update;
    std::function<void(const UpdateCheckResult& info)> on_install_channel_update;
    std::function<void()> on_create_desktop_shortcut;
    std::function<bool(bool enable, std::wstring* out_msg)> on_toggle_default_fm;
    std::function<bool(bool enable, std::wstring* out_msg)> on_toggle_autostart;
    std::function<void(const core::AppSettings& updated)> on_apply;
    bool is_default_fm = false;
    bool is_autostart = false;
    std::wstring index_status_text;
};

// Frameless Win11 Acrylic/Mica glass Settings Center dialog (Stage F4).
// Opens (or focuses) the independent modeless Blink Settings Center window so the user
// can keep operating Blink side-by-side while adjusting settings in real time.
void OpenModelessSettingsDialog(
    HWND owner,
    const core::AppSettings& settings,
    const core::ThemePalette& palette,
    const SettingsDialogCallbacks& cbs);

void SyncSettingsDialogTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette);
void SetSettingsDialogToast(const std::wstring& msg);
void SetSettingsDialogUpdateReport(const MultiChannelUpdateReport& report);
void CloseSettingsDialogIfOpen();

// Unified glass First-Run Welcome dialog with toggle switches for Default File Manager, Auto-Start,
// and creating a clean Desktop shortcut (with optional exe relocation).
bool ShowFirstRunDialog(
    HWND owner,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette,
    bool& out_default_fm,
    bool& out_autostart,
    bool& out_create_shortcut);

} // namespace blink::app
