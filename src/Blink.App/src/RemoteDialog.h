#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/Remote/RemoteClient.h"
#include "Blink/Remote/ShareServer.h"

#include <windows.h>

namespace blink::app {

// Opens Blink's native frameless DCompHost glass "Add / Edit Remote Storage Connection" dialog.
// Syncs Acrylic/Mica backdrop & ThemePalette with the main window (zero control ghosting).
bool ShowAddRemoteConnectionDialog(HWND owner, remote::RemoteProfile& out_profile,
                                   bool is_edit,
                                   const core::ThemeConfig& theme,
                                   const core::ThemePalette& palette,
                                   const remote::LanPeerInfo* lan_peer = nullptr);

} // namespace blink::app
