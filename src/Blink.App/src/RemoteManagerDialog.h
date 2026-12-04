#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Remote/RemoteClient.h"

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace blink::app {

struct RemoteManagerCallbacks {
    std::function<std::vector<remote::RemoteProfile>()> get_profiles;
    std::function<void()> on_add_remote;
    std::function<void(int remote_idx)> on_open_remote;
    std::function<void(const std::wstring& drive_letter)> on_open_mounted_drive;
    std::function<void(int remote_idx)> on_edit_remote;
    std::function<void(int remote_idx)> on_delete_remote;
    std::function<void(int remote_idx)> on_toggle_mount;
};

// Opens (or focuses) the independent modeless Blink Remote Storage & Mount Center window.
// Stays completely decoupled from the main Blink window and syncs live with Blink's theme.
void OpenModelessRemoteManagerDialog(
    HWND owner,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette,
    const RemoteManagerCallbacks& cbs);

void SyncRemoteManagerDialogTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette);
void RefreshRemoteManagerDialogIfOpen(const std::wstring& toast = L"");
void CloseRemoteManagerDialogIfOpen();

} // namespace blink::app
