#pragma once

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
    std::function<bool(bool enable, std::wstring* out_msg)> on_toggle_default_fm;
    bool is_default_fm = false;
    std::wstring index_status_text;
};

// Frameless Win11 Acrylic/Mica glass Settings Center dialog (Stage F4).
// Returns true if user saved changes to settings.
bool ShowSettingsDialog(
    HWND owner,
    core::AppSettings& settings,
    const core::ThemePalette& palette,
    const SettingsDialogCallbacks& cbs);

} // namespace blink::app
