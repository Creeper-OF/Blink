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
// Registers a lightweight in-memory Explorer folder view proxy with CLSID_ShellWindows (SWC_EXPLORER)
// so Windows delivers the exact target file(s) via IFolderView::SelectAndPositionItems / IShellView::SelectItem
// with zero DLL injection, zero admin rights, and zero persistent registry footprint.
class ShellSelectBridge final {
public:
    using SelectItemsCallback = std::function<void(const std::wstring& folder_path,
                                                   std::vector<std::wstring> selected_full_paths)>;

    ShellSelectBridge();
    ~ShellSelectBridge();

    ShellSelectBridge(const ShellSelectBridge&) = delete;
    ShellSelectBridge& operator=(const ShellSelectBridge&) = delete;

    void Initialize(HWND hwnd, SelectItemsCallback on_select);

    // Updates the active local directory advertised to IShellWindows.
    // Passing an empty path (Home / Remote view) revokes active folder matching until a local folder is entered.
    void UpdateCurrentFolder(const std::wstring& local_dir_path);

    // Revokes registration from IShellWindows and detaches callbacks.
    void Shutdown();

    bool IsRegisteredInShellWindows() const noexcept;

    // Exposed for deterministic in-process unit testing of the full COM QueryService -> IFolderView/IShellView chain.
    IDispatch* GetBrowserDispatchForTesting() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace blink::ops
