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
    bool has_submenu = false;
    ShellExtIcon icon;
    std::vector<ShellExtSubItem> children;
};

// Dedicated STA COM worker thread that queries Windows Explorer IContextMenu
// third-party shell extensions (Bandizip, 7-Zip, Git, VS Code, etc.) off the UI thread
// and invokes selected commands cleanly without spawning a child process.
class ShellMenuBridge final {
public:
    ShellMenuBridge() = default;
    ~ShellMenuBridge();

    ShellMenuBridge(const ShellMenuBridge&) = delete;
    ShellMenuBridge& operator=(const ShellMenuBridge&) = delete;

    // Pre-warms the STA COM thread in the background so the first right-click is fast.
    void Prewarm();

    void QueryAsync(uint64_t gen,
                    HWND owner_hwnd,
                    UINT notify_msg,
                    std::vector<std::wstring> paths,
                    bool bg_mode,
                    bool extended_verbs);

    // Waits up to wait_ms for results of `gen` so fast queries render in a single frame.
    bool WaitAndTakeResults(uint64_t gen, uint32_t wait_ms, std::vector<ShellExtItem>& out_items);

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
};

} // namespace blink::app
