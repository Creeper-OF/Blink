#pragma once

#include "Blink/Core/Theme.h"
#include "Blink/FileOps/FileOps.h"

#include <windows.h>

namespace blink::app {

// Opens Blink's frameless DCompHost Mica/Acrylic glass conflict resolution dialog.
// Must be invoked on the UI thread (worker threads dispatch via kMsgTransferConflictPrompt).
ops::ConflictResolution ShowBlinkConflictDialog(
    HWND owner,
    const ops::TransferConflictInfo& info,
    const core::ThemeConfig& theme,
    const core::ThemePalette& palette);

} // namespace blink::app
