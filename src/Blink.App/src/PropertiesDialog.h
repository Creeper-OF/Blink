#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Remote/RemoteClient.h"
#include "Blink/Remote/ShareServer.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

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

struct RemoteItemPropsSpec {
    std::wstring name;
    std::wstring remote_path;
    bool is_directory = false;
    uint64_t size_bytes = 0;
    uint64_t modified_ft = 0;
};

// Opens Blink's frameless glass Properties dialog for a remote SFTP/WebDAV file, folder, or multi-selection.
void ShowBlinkRemotePropertiesDialog(
    HWND owner,
    const remote::RemoteProfile& profile,
    const std::vector<RemoteItemPropsSpec>& items,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette);

} // namespace blink::app
