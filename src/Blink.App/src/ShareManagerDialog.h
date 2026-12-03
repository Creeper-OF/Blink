#pragma once

#include "Blink/Remote/ShareServer.h"

#include <windows.h>

#include <string>

namespace blink::app {

// Opens the NAS-style centralized Blink File Sharing Manager modal dialog.
// If initial_add_path is non-empty, offers/pre-adds that folder or drive into the share list.
// Returns true if configuration was saved/applied.
bool ShowShareManagerDialog(HWND owner, remote::ShareConfig& cfg, bool is_dark,
                            const std::wstring& initial_add_path = L"");

} // namespace blink::app
