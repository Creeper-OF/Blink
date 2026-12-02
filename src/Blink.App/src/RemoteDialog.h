#pragma once

#include "Blink/Remote/RemoteClient.h"

#include <windows.h>

namespace blink::app {

// Opens a clean, IME-friendly native "Add SFTP / WebDAV Connection" window.
// Returns true if the user clicked Connect/Save and populates out_profile.
bool ShowAddRemoteConnectionDialog(HWND owner, remote::RemoteProfile& out_profile);

} // namespace blink::app
