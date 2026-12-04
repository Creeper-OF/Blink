#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace blink::app {

struct ShellExtIcon {
    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<uint8_t> bgra; // Premultiplied BGRA pixels
    bool empty() const noexcept { return width == 0 || height == 0 || bgra.empty(); }
};

struct StaticShellVerb {
    std::wstring label;
    std::wstring command_template;
    std::wstring key_name_lower;
    bool extended_only = false; // True when registry value "Extended" is present (Shift+Right-Click)
    ShellExtIcon icon;
};

struct ShellExtSubItem {
    std::wstring label;
    uint32_t cmd_id = 0;
    bool separator = false;
    ShellExtIcon icon;
};

struct ShellExtItem {
    std::wstring label;
    std::wstring verb;
    uint32_t cmd_id = 0;
    int menu_pos = -1;
    bool has_submenu = false;
    bool submenu_loaded = false;
    ShellExtIcon icon;
    std::vector<ShellExtSubItem> children;
};

enum class StaticVerbScope : uint8_t {
    File = 0,
    Directory = 1,
    DirectoryBackground = 2
};

// Fast (<2ms, in-memory cached) static registry verb reader.
// Respects Windows registry visibility switches: LegacyDisable, ProgrammaticAccessOnly, and Extended.
std::vector<StaticShellVerb> GetCachedStaticShellVerbs(StaticVerbScope scope, bool include_extended);
void InvalidateStaticShellVerbCache();
bool ExecuteStaticShellVerb(const StaticShellVerb& verb, const std::wstring& target_path, bool is_bg);

struct ManagedContextMenuItem {
    std::wstring label;
    std::wstring category; // L"文件" / L"文件夹" / L"空白处" / L"COM 扩展"
    std::wstring reg_key;  // Static: relative path under Software\Classes (e.g. "*\shell\VSCode"); COM: "{CLSID}"
    bool is_com_ext = false;
    bool enabled = true;
    ShellExtIcon icon;
};

// Enumerates third-party static verbs & COM ShellEx handlers for Blink Settings -> 右键菜单.
std::vector<ManagedContextMenuItem> EnumerateManagedContextMenuItems();
// Zero-admin HKCU toggle affecting BOTH Blink and native Windows Explorer!
bool SetManagedContextMenuItemEnabled(const ManagedContextMenuItem& item, bool enable, std::wstring* out_msg = nullptr);

// Dedicated STA COM worker thread that queries Windows Explorer IContextMenu
// dynamic shell extensions (Bandizip, Huorong, Win11 MSIX extensions) purely in the
// background without EVER blocking or jumping Blink's instant Fluent context menu.
class ShellMenuBridge final {
public:
    ShellMenuBridge() = default;
    ~ShellMenuBridge();

    ShellMenuBridge(const ShellMenuBridge&) = delete;
    ShellMenuBridge& operator=(const ShellMenuBridge&) = delete;

    void Prewarm();

    void QueryAsync(uint64_t gen,
                    HWND owner_hwnd,
                    UINT notify_msg,
                    std::vector<std::wstring> paths,
                    bool bg_mode,
                    bool extended_verbs);

    bool WaitAndTakeResults(uint64_t gen, uint32_t wait_ms, std::vector<ShellExtItem>& out_items);
    bool LoadSubmenuSync(uint64_t gen, int menu_pos, std::vector<ShellExtSubItem>& out_children, uint32_t wait_ms = 250);

    void InvokeAsync(uint64_t gen, uint32_t cmd_id, POINT screen_pt);

    void CancelActive();
    void Shutdown();

    bool TakeResults(uint64_t gen, std::vector<ShellExtItem>& out_items);

private:
    struct PendingQuery {
        uint64_t gen = 0;
        HWND owner_hwnd = nullptr;
        UINT notify_msg = 0;
        std::vector<std::wstring> paths;
        bool bg_mode = false;
        bool extended_verbs = false;
    };

    struct PendingInvoke {
        uint64_t gen = 0;
        uint32_t cmd_id = 0;
        POINT screen_pt{};
    };

    struct PendingSubmenu {
        uint64_t gen = 0;
        int menu_pos = -1;
        uint64_t req_id = 0;
    };

    void EnsureStarted();
    void ThreadMain();

    std::mutex mu_;
    std::condition_variable ready_cv_;
    std::condition_variable result_cv_;
    bool started_ = false;
    bool ready_ = false;
    bool stopping_ = false;
    std::thread worker_;
    HWND bridge_hwnd_ = nullptr;

    std::atomic<uint64_t> latest_gen_{0};
    bool has_pending_query_ = false;
    PendingQuery pending_query_;
    bool has_pending_invoke_ = false;
    PendingInvoke pending_invoke_;

    uint64_t result_gen_ = 0;
    std::vector<ShellExtItem> result_items_;

    std::condition_variable sub_cv_;
    bool has_pending_sub_ = false;
    PendingSubmenu pending_sub_;
    uint64_t next_sub_req_id_ = 1;
    uint64_t sub_done_req_id_ = 0;
    std::vector<ShellExtSubItem> sub_result_;
};

} // namespace blink::app
