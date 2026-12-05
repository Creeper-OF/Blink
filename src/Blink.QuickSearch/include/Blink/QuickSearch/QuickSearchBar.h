#pragma once

#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/Theme.h"
#include "Blink/QuickSearch/AppIndexer.h"
#include "Blink/UI/DCompHost.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace blink::quicksearch {

struct QuickSearchCallbacks {
    // Called when user presses Tab without explicitly arrow-selecting a specific file:
    // expands into full Blink File Manager (with global search results if query is non-empty).
    std::function<void(const std::wstring& query)> on_expand_to_blink;

    // Called when user explicitly selected an item (arrow keys / mouse) and presses Tab,
    // or right-clicks -> "打开文件所在位置".
    std::function<void(const std::wstring& target_path)> on_open_in_folder;

    // Optional: returns a pointer to the live BLK6 memory-mapped file index (may be null if not loaded).
    std::function<const core::BlkIndex*()> get_file_index;
};

// Wox-inspired pure native C++20/Direct2D/DirectComposition floating search bar.
// Zero IPC, zero WebSocket, zero cold-wake delay (<16ms summon).
class QuickSearchBar final {
public:
    QuickSearchBar() = default;
    ~QuickSearchBar();

    QuickSearchBar(const QuickSearchBar&) = delete;
    QuickSearchBar& operator=(const QuickSearchBar&) = delete;

    bool Initialize(HINSTANCE instance,
                    const core::ThemeConfig& theme,
                    const core::ThemePalette& palette,
                    QuickSearchCallbacks callbacks);

    void Shutdown();

    void ApplyTheme(const core::ThemeConfig& theme, const core::ThemePalette& palette);
    void Toggle();
    void Show();
    void Hide();
    bool IsVisible() const noexcept { return visible_; }
    HWND Hwnd() const noexcept { return hwnd_; }

    // Triggers a background refresh of the installed application index.
    void RefreshAppIndexAsync();

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK StaticEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(UINT msg, WPARAM wp, LPARAM lp);
    LRESULT EditProc(UINT msg, WPARAM wp, LPARAM lp);

    void RunQueryNow();
    void UpdateWindowHeight(bool reposition = false);
    void Render();
    void ExecuteSelected(bool run_as_admin = false);
    void HandleTabKey();
    void ShowItemContextMenu(int item_idx, POINT screen_pt);
    int HitTestRow(float dip_x, float dip_y) const;
    void EnsureSelectionVisible();
    void CopyTextToClipboard(const std::wstring& text) const;

    static constexpr int kBarWidthDip = 680;
    static constexpr int kInputHeightDip = 62;
    static constexpr int kRowHeightDip = 48;
    static constexpr int kFooterHeightDip = 30;
    static constexpr int kMaxVisibleRows = 8;

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND edit_hwnd_ = nullptr;
    WNDPROC orig_edit_proc_ = nullptr;

    ui::DCompHost host_;
    core::ThemeConfig theme_;
    core::ThemePalette palette_;
    QuickSearchCallbacks callbacks_;
    AppIndexer app_indexer_;

    bool visible_ = false;
    bool suppress_deactivate_hide_ = false;
    bool caret_visible_ = true;

    std::wstring query_;
    std::vector<SearchResultItem> results_;
    double last_elapsed_ms_ = 0.0;
    uint32_t total_file_matches_ = 0;

    int selected_idx_ = 0;
    int hovered_idx_ = -1;
    int scroll_top_ = 0;
    bool user_picked_item_ = false; // True once user moves selection with Up/Down or clicks/hovers
};

} // namespace blink::quicksearch
