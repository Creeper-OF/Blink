#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>
#include <oaidl.h>

namespace blink::ops {

// Bridges Windows Shell's SHOpenFolderAndSelectItems (used by Chrome, Edge, Firefox, WeChat,
// QQ, VS Code, Steam, etc. for "Show in folder" / "打开文件所在位置") directly into Blink!
// Runs a dedicated background COM STA pump thread registering SWC_BROWSER + RegisterPending
// + IWebBrowserApp::get_Document() -> IServiceProvider -> IShellView / IFolderView across all
// namespace PIDL aliases (FileSystem, KnownFolders, and UserFiles) with 0.00ms UI thread overhead.
class ShellSelectBridge final {
public:
    using SelectItemsCallback = std::function<void(const std::wstring& folder_path,
                                                   std::vector<std::wstring> selected_full_paths)>;

    ShellSelectBridge();
    ~ShellSelectBridge();

    ShellSelectBridge(const ShellSelectBridge&) = delete;
    ShellSelectBridge& operator=(const ShellSelectBridge&) = delete;

    void Initialize(HWND hwnd, SelectItemsCallback on_select);

    // Asynchronously updates the active local directory advertised to IShellWindows (0ms UI cost).
    // When force_reregister is true (e.g. external folder open triggered by SHOpenFolderAndSelectItems),
    // revokes and re-runs RegisterPending + Register so DShellWindowsEvents::WindowRegistered fires immediately.
    void UpdateCurrentFolder(const std::wstring& local_dir_path, bool force_reregister = false);

    // Waits until all queued folder updates have been processed by the background STA thread (for tests).
    bool WaitUntilSynced(DWORD timeout_ms = 3000) const;

    // Revokes registration from IShellWindows, stops background STA pump, and detaches callbacks.
    void Shutdown();

    bool IsRegisteredInShellWindows() const noexcept;

    // Exposed for deterministic in-process unit testing of the full COM get_Document -> QueryService chain.
    IDispatch* GetBrowserDispatchForTesting() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace blink::ops
