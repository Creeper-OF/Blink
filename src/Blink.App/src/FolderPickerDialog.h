#pragma once

#include "Blink/Core/Theme.h"

#include <windows.h>

#include <string>

namespace blink::app {

// Blink's own native frameless DCompHost glass folder picker (zero Windows Explorer IFileOpenDialog!).
// Returns true and writes the selected directory or drive path to out_path.
bool ShowBlinkFolderPicker(HWND owner,
                           const core::ThemeConfig& theme,
                           const core::ThemePalette& palette,
                           std::wstring& out_path,
                           const std::wstring& title = L"选择文件夹或磁盘");

} // namespace blink::app
