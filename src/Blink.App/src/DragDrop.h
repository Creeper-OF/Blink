#pragma once

#include <cstdint>
#include <functional>
#include <ole2.h>
#include <string>
#include <vector>

namespace blink::app {

// Sentinel path emitted to DropTargetCallbacks when an internal Blink remote drag hovers/drops.
inline constexpr const wchar_t* kInternalRemoteDragSentinel = L"__BLINK_INTERNAL_REMOTE_DRAG__";

// Thresholds for advertising direct real-path CF_HDROP and in-memory TYMED_HGLOBAL alongside
// virtual CFSTR_FILEDESCRIPTORW / CFSTR_FILECONTENTS streams so browsers (Chrome/Edge/Firefox
// drag-drop AND Ctrl+V webpage upload) and IM apps (WeChat/QQ/Telegram) receive native files
// without blocking hover on multi-gigabyte remote folders/videos.
inline constexpr size_t kMaxRemoteHdropFileCount = 32;
inline constexpr uint64_t kMaxRemoteHdropTotalBytes = 64ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kMaxRemoteHglobalFileBytes = 64ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kRemoteStagingRetentionMs = 2ULL * 60ULL * 60ULL * 1000ULL; // 2 hours

struct RemoteDragItem {
    std::wstring name;          // Leaf or relative path (backslash-separated for Explorer)
    std::wstring remote_path;   // Full normalized remote path (e.g. L"/Movies/demo.mp4")
    bool is_directory = false;
    uint64_t size_bytes = 0;
};

using RemoteExpandItemsFn = std::function<std::vector<RemoteDragItem>(const std::vector<RemoteDragItem>& roots)>;
using RemoteFetchToTempFn = std::function<bool(const RemoteDragItem& item, const std::wstring& temp_file_path)>;

struct RemoteDragResult {
    DWORD effect = DROPEFFECT_NONE;
    bool external_consumed = false;
    bool any_external_fetch_failed = false;
};

struct FileDragOutcome {
    HRESULT hr = S_OK;
    DWORD drop_effect = DROPEFFECT_NONE;
    DWORD performed_effect = DROPEFFECT_NONE;
    DWORD logical_effect = DROPEFFECT_NONE;
    bool has_performed_effect = false;
    bool has_logical_effect = false;
};

// Initiates a standard Windows OLE CF_HDROP drag operation (supports cross-process
// drag to Explorer/Desktop/Browsers/WeChat/other Blink windows, plus intra-window dual-pane drag).
// When `prefer_move == true` (e.g. Recycle Bin drag-out), advertises CFSTR_PREFERREDDROPEFFECT = DROPEFFECT_MOVE
// and captures CFSTR_PERFORMEDDROPEFFECT / CFSTR_LOGICALPERFORMEDDROPEFFECT feedback from targets.
FileDragOutcome StartFileDragDropEx(const std::vector<std::wstring>& paths, bool prefer_move = false);
DWORD StartFileDragDrop(const std::vector<std::wstring>& paths);

// Creates a standalone COM IDataObject backed by local CF_HDROP (+ optional CFSTR_PREFERREDDROPEFFECT = MOVE).
// Caller owns 1 reference and must call Release(). Exposed for deterministic COM unit tests.
IDataObject* CreateLocalFileDataObject(const std::vector<std::wstring>& paths, bool prefer_move = false);
bool QueryLocalFileDataObjectEffects(IDataObject* obj,
                                     bool& out_has_performed,
                                     DWORD& out_performed_effect,
                                     bool& out_has_logical,
                                     DWORD& out_logical_effect);

// Initiates a driver-free OLE remote file drag operation:
// - Always exposes BlinkInternalRemoteDragV1 first so intra-Blink drops stay 100% async with 0ms hover.
// - Automatically exposes real-filename CF_HDROP for web/IM-sized file selections (<= 32 files, <= 64 MB)
//   with deduplicated per-session local staging so Chrome/Edge/Firefox/WeChat/QQ drops work natively.
// - Exposes CFSTR_FILEDESCRIPTORW (FD_UNICODE) + CFSTR_FILECONTENTS (both TYMED_HGLOBAL and TYMED_ISTREAM)
//   for Chromium background MTA virtual-file extraction and Explorer recursive folder / large-file streaming.
RemoteDragResult StartRemoteFileDragDrop(const std::vector<RemoteDragItem>& items,
                                         RemoteExpandItemsFn expand_fn,
                                         RemoteFetchToTempFn fetch_fn);

// Creates a standalone COM IDataObject backed by Blink's remote staging & virtual-stream engine.
// Caller owns 1 reference and must call Release(). Exposed for deterministic COM/MTA unit tests.
IDataObject* CreateRemoteFileDataObject(const std::vector<RemoteDragItem>& items,
                                        RemoteExpandItemsFn expand_fn,
                                        RemoteFetchToTempFn fetch_fn,
                                        DWORD preferred_effect = DROPEFFECT_COPY,
                                        const std::wstring& custom_staging_root = L"");

// Sweeps stale `%TEMP%\BlinkDragOut\s_*` staging directories older than `max_age_ms`
// (pass `max_age_ms = 0` to purge all staging subdirectories under `custom_staging_root` / default root).
size_t PruneStaleRemoteDragStagingDirs(uint64_t max_age_ms = kRemoteStagingRetentionMs,
                                       const std::wstring& custom_staging_root = L"");

// Publishes remote files/folders to the Windows OLE clipboard (CF_HDROP for <=64MB file selections +
// CFSTR_FILEDESCRIPTORW + CFSTR_FILECONTENTS + CFSTR_PREFERREDDROPEFFECT) so Ctrl+C / Ctrl+X in Blink
// can be pasted directly into Browser web upload boxes (Gemini, GitHub, Notion, etc.), WeChat/QQ, and Explorer!
bool SetRemoteClipboardFiles(const std::vector<RemoteDragItem>& items,
                             RemoteExpandItemsFn expand_fn,
                             RemoteFetchToTempFn fetch_fn,
                             bool is_cut);

// Releases Blink's remote OLE clipboard data object if it is still the active clipboard owner.
void ClearRemoteClipboardIfOwned();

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
bool HasVolatileDefaultFmRunEntry();
bool SetBlinkDefaultFileManager(bool enable, bool manage_autostart = true, std::wstring* status_msg = nullptr);
bool SetBlinkDefaultFileManagerForExe(bool enable, const std::wstring& target_exe_path,
                                      bool manage_autostart = true, std::wstring* status_msg = nullptr);
// Fast (<3ms, zero-UI, HIGH_PRIORITY_CLASS) logon helper invoked via `Blink.exe --register-volatile`.
bool RegisterVolatileAssocSilently();

// User-controlled Windows logon auto-start (`Blink.exe --minimized` into System Tray).
// Verifies target executable existence, honors/clears Win10/11 Explorer\StartupApproved\Run
// Task Manager disable flags, consolidates duplicate Run entries, and self-heals moved/updated paths.
std::wstring ExtractExecutableFromRunCommand(const std::wstring& cmd_line);
bool IsStartupApprovedBinaryBlobEnabled(const uint8_t* data, size_t len) noexcept;

bool IsBlinkAutoStartEnabledAt(const std::wstring& run_subkey,
                               const std::wstring& approved_subkey,
                               bool require_existing_target = true);
bool SetBlinkAutoStartForExeAt(bool enable,
                               const std::wstring& target_exe_path,
                               bool restore_volatile_run_if_disabled,
                               const std::wstring& run_subkey,
                               const std::wstring& approved_subkey,
                               std::wstring* status_msg = nullptr);
void SyncAndHealBlinkStartupRegistrationsAt(bool prefer_default_fm,
                                            const std::wstring& current_exe_path,
                                            const std::wstring& run_subkey,
                                            const std::wstring& approved_subkey,
                                            bool refresh_live_volatile_assoc);

bool IsBlinkAutoStartEnabled();
bool SetBlinkAutoStart(bool enable, std::wstring* status_msg = nullptr, bool restore_volatile_run_if_disabled = false);
bool SetBlinkAutoStartForExe(bool enable, const std::wstring& target_exe_path,
                             bool restore_volatile_run_if_disabled = false, std::wstring* status_msg = nullptr);
void SyncAndHealBlinkStartupRegistrations(bool prefer_default_fm);

} // namespace blink::app
