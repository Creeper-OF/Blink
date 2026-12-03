#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Remote/ShareServer.h"

#include <windows.h>

#include <string>

namespace blink::app {

// Opens the NAS-style centralized Blink File Sharing Manager modal dialog,
// styled to match Blink's active ThemePalette (accent, surfaces, dark/light mode).
bool ShowShareManagerDialog(HWND owner, remote::ShareConfig& cfg, const core::ThemePalette& palette,
                            const std::wstring& initial_add_path = L"");

} // namespace blink::app
