#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Remote/ShareServer.h"

#include <windows.h>

#include <functional>
#include <string>

namespace blink::app {

// Opens Blink's self-written Properties dialog using DCompHost frameless Mica/Acrylic glass UI.
// Returns true if share_cfg was modified and should be saved/applied.
bool ShowBlinkPropertiesDialog(
    HWND owner,
    const std::wstring& path,
    remote::ShareConfig& share_cfg,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette,
    const std::function<void()>& on_open_system_props,
    const std::function<void()>& on_open_share_manager,
    const std::wstring& display_name_override = L"",
    const std::wstring& display_location_override = L"");

} // namespace blink::app
