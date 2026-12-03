#pragma once

#include <functional>
#include <ole2.h>
#include <string>
#include <vector>

namespace blink::app {

// Initiates a standard Windows OLE CF_HDROP drag operation (supports cross-process
// drag to Explorer/Desktop/WeChat/other Blink windows, plus intra-window dual-pane drag).
// Returns the resulting DROPEFFECT (DROPEFFECT_NONE, DROPEFFECT_COPY, or DROPEFFECT_MOVE).
DWORD StartFileDragDrop(const std::vector<std::wstring>& paths);

// Callbacks invoked on the UI thread when external or internal files are dragged over Blink.
struct DropTargetCallbacks {
    std::function<DWORD(POINT screen_pt, DWORD key_state, DWORD allowed_effect,
                        const std::vector<std::wstring>& paths)> on_over;
    std::function<void()> on_leave;
    std::function<DWORD(POINT screen_pt, DWORD key_state, DWORD allowed_effect,
                        const std::vector<std::wstring>& paths)> on_drop;
};

// Creates a COM IDropTarget suitable for RegisterDragDrop(hwnd, target).
// Caller owns one reference and must Release() after RevokeDragDrop().
IDropTarget* CreateBlinkDropTarget(DropTargetCallbacks callbacks);

// Zero-admin per-user (HKCU) VOLATILE (RAM-only) default file manager registration.
// Uses REG_OPTION_VOLATILE so if Blink is deleted and Windows reboots, the folder
// association evaporates automatically and restores Windows Explorer cleanly!
bool IsBlinkDefaultFileManager();
bool SetBlinkDefaultFileManager(bool enable, bool manage_autostart = true, std::wstring* status_msg = nullptr);
// Fast (<3ms, zero-UI, HIGH_PRIORITY_CLASS) logon helper invoked via `Blink.exe --register-volatile`.
bool RegisterVolatileAssocSilently();

// User-controlled Windows logon auto-start (`Blink.exe --minimized` into System Tray).
bool IsBlinkAutoStartEnabled();
bool SetBlinkAutoStart(bool enable, std::wstring* status_msg = nullptr);

} // namespace blink::app
