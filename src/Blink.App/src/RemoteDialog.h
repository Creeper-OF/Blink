#pragma once

#include "Blink/Remote/RemoteClient.h"

#include <windows.h>

namespace blink::app {

// Opens a clean, IME-friendly native "Add / Edit Remote Storage Connection" window.
// When is_edit is true, pre-populates all fields from out_profile.
bool ShowAddRemoteConnectionDialog(HWND owner, remote::RemoteProfile& out_profile,
                                   bool is_edit = false, bool is_dark = true);

} // namespace blink::app
