#pragma once

#include "Blink/FileOps/FileOps.h"
#include "Blink/Remote/RemoteClient.h"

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

// Opens the Batch Rename dialog for >= 2 selected items in a Remote SFTP/WebDAV directory.
bool ShowRemoteBatchRenameDialog(HWND owner,
                                 const remote::RemoteProfile& profile,
                                 const std::vector<ops::BatchRenameInputItem>& items,
                                 const std::vector<std::wstring>& existing_sibling_names,
                                 std::wstring* out_message = nullptr);

} // namespace blink::app
