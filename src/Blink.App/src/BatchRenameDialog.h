#pragma once

#include "Blink/FileOps/FileOps.h"

#include <string>
#include <vector>
#include <windows.h>

namespace blink::app {

// Opens an interactive native Batch Rename dialog with live before->after preview
// and conflict detection. Returns true if files were renamed.
bool ShowBatchRenameDialog(HWND owner,
                           const std::vector<std::wstring>& paths,
                           ops::UndoManager& undo_mgr,
                           std::wstring* out_message = nullptr);

} // namespace blink::app
