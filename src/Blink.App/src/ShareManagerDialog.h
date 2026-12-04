#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Remote/ShareServer.h"

#include <windows.h>

#include <functional>
#include <string>

namespace blink::app {

// Opens (or focuses) the independent modeless Blink Sharing Center window so the user
// can keep operating Blink side-by-side without blocking the main file manager.
void OpenModelessShareManagerDialog(
    HWND owner,
    const remote::ShareConfig& cfg,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette,
    std::function<void(const remote::ShareConfig& updated)> on_save,
    const std::wstring& initial_add_path = L"");

void SyncShareManagerDialogTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette);
void CloseShareManagerDialogIfOpen();

} // namespace blink::app
