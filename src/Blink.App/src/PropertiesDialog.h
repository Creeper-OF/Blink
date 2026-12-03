#pragma once

#include "Blink/Remote/ShareServer.h"

#include <windows.h>

#include <functional>
#include <string>

namespace blink::app {

// Opens Blink's self-written Properties dialog (General metadata + attributes + integrated Blink Sharing).
// Returns true if share_cfg was modified and should be saved/applied.
bool ShowBlinkPropertiesDialog(
    HWND owner,
    const std::wstring& path,
    remote::ShareConfig& share_cfg,
    bool is_dark,
    const std::function<void()>& on_open_system_props,
    const std::function<void()>& on_open_share_manager);

} // namespace blink::app
