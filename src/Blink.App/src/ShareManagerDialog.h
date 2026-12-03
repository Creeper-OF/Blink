#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Remote/ShareServer.h"

#include <windows.h>

#include <string>

namespace blink::app {

// Opens the NAS-style centralized Blink File Sharing Manager modal dialog,
// using Blink's own DCompHost frameless Mica/Acrylic glass UI and ThemePalette.
bool ShowShareManagerDialog(HWND owner, remote::ShareConfig& cfg,
                            const core::ThemeConfig& theme, const core::ThemePalette& palette,
                            const std::wstring& initial_add_path = L"");

} // namespace blink::app
