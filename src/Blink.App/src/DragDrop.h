#pragma once

#include <cstdint>
#include <functional>
#include <ole2.h>
#include <string>
#include <vector>

namespace blink::app {

// Sentinel path emitted to DropTargetCallbacks when an internal Blink remote drag hovers/drops.
inline constexpr const wchar_t* kInternalRemoteDragSentinel = L"__BLINK_INTERNAL_REMOTE_DRAG__";

struct RemoteDragItem {
    std::wstring name;          // Leaf or relative path (backslash-separated for Explorer)
    std::wstring remote_path;   // Full normalized remote path (e.g. L"/Movies/demo.mp4")
    bool is_directory = false;
    uint64_t size_bytes = 0;
};

using RemoteFetchToTempFn = std::function<bool(const RemoteDragItem& item, const std::wstring& temp_file_path)>;

// Initiates a standard Windows OLE CF_HDROP drag operation (supports cross-process
// drag to Explorer/Desktop/WeChat/other Blink windows, plus intra-window dual-pane drag).
// Returns the resulting DROPEFFECT (DROPEFFECT_NONE, DROPEFFECT_COPY, or DROPEFFECT_MOVE).
DWORD StartFileDragDrop(const std::vector<std::wstring>& paths);

// Initiates a driver-free OLE virtual file drag operation using CFSTR_FILEDESCRIPTORW +
// CFSTR_FILECONTENTS (native Windows Explorer / Desktop support) plus an internal Blink
// format so intra-window dual-pane drops run asynchronously with Blink's progress bar.
DWORD StartRemoteFileDragDrop(const std::vector<RemoteDragItem>& items, RemoteFetchToTempFn fetch_fn);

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
