#pragma once

#include "ShellMenuBridge.h"
#include "Blink/Core/Theme.h"
#include "Blink/UI/Animation.h"
#include "Blink/UI/DCompHost.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace blink::app {

enum class CtxAction : uint8_t {
    None = 0,
    Open,
    OpenInNewTab,
    QuickPreview,
    Cut,
    Copy,
    Paste,
    Rename,
    DeleteRecycle,
    DeletePermanent,
    CopyPath,
    ExtractArchive,
    NewFolder,
    NewTextFile,
    Refresh,
    Undo,
    ToggleView,
    ToggleSplit,
    OpenTerminal,
    Properties,
    SystemMoreOptions,
    ShellExtCommand,
    RemoteConnect,
    RemoteEdit,
    RemoteDelete,
    RemoteUploadFiles,
    RemoteDownloadTo,
    RemoteNewFolder,
    RemoteDeleteItem,
    ShareItem,
    DriveOpen,
    DriveShare,
    DriveProperties,
    ViewDetails,
    ViewGrid,
    ViewCompact,
    ToggleHiddenFiles,
    PrefAppearance,
    PrefSettingsCenter,
    PrefShareCenter,
    PrefRebuildIndex,
    PrefToggleCloseTray,
    PrefToggleDefaultFm,
    PrefExitApp
};

struct CtxMenuItem {
    std::wstring icon;
    std::wstring label;
    std::wstring shortcut;
    CtxAction action = CtxAction::None;
    bool separator = false;
    bool danger = false;
    bool has_submenu = false;
    uint32_t shell_cmd_id = 0;
    int shell_ext_idx = -1;
    ShellExtIcon ext_icon;
};

struct CtxMenuState {
    bool open = false;
    bool for_items = false; // true = file/folder menu (with Win11 top icon bar), false = empty area menu
    int target_pane = 0;
    uint64_t menu_gen = 0;
    float anchor_x = 0.0f;
    float anchor_y = 0.0f;
    float last_win_w = 1280.0f;
    float last_win_h = 800.0f;
    ui::RectF popup_rect{};
    std::vector<CtxMenuItem> quick_bar; // Top 4 Win11 quick action buttons (Cut/Copy/Rename/Delete)
    std::vector<CtxMenuItem> items;
    std::vector<ui::RectF> quick_rects;
    std::vector<ui::RectF> item_rects;
    int hovered_quick = -1;
    int hovered_item = -1;

    // Synced Windows Explorer third-party shell extensions (Bandizip, 7-Zip, Git, VS Code, etc.)
    std::vector<ShellExtItem> shell_ext_items;
    std::function<bool(int menu_pos, std::vector<ShellExtSubItem>&)> lazy_load_submenu;
    bool sub_open = false;
    int sub_parent_idx = -1;
    ui::RectF sub_popup_rect{};
    std::vector<CtxMenuItem> sub_items;
    std::vector<ui::RectF> sub_item_rects;
    int sub_hovered_item = -1;
    float last_hover_x = 0.0f;
    float last_hover_y = 0.0f;
    float sub_anchor_x = 0.0f;
    float sub_anchor_y = 0.0f;

    void Close() noexcept {
        open = false;
        hovered_quick = -1;
        hovered_item = -1;
        sub_open = false;
        sub_parent_idx = -1;
        sub_items.clear();
        sub_item_rects.clear();
        sub_hovered_item = -1;
        shell_ext_items.clear();
        lazy_load_submenu = nullptr;
    }

    bool ContainsPoint(float x, float y) const noexcept {
        if (!open) return false;
        if (popup_rect.Contains(x, y)) return true;
        if (sub_open && sub_popup_rect.Contains(x, y)) return true;
        return false;
    }

    void OpenForItem(int pane_idx, float x, float y, float win_w, float win_h,
                     bool is_dir, bool is_archive);
    void OpenForEmpty(int pane_idx, float x, float y, float win_w, float win_h);
    void OpenForRemote(int remote_idx, float x, float y, float win_w, float win_h);
    void OpenForRemoteItem(int pane_idx, float x, float y, float win_w, float win_h, bool is_dir);
    void OpenForRemoteEmpty(int pane_idx, float x, float y, float win_w, float win_h);
    void OpenForDrive(int drive_idx, float x, float y, float win_w, float win_h);
    void OpenForViewDropdown(float x, float y, float win_w, float win_h, int view_mode, bool show_hidden);
    void OpenForAppPrefs(float x, float y, float win_w, float win_h, int close_action, bool is_default_fm);

    bool InjectShellExtItems(uint64_t gen, std::vector<ShellExtItem> ext_items, float win_w, float win_h);

    bool UpdateHover(float x, float y);
    CtxAction HitTestClick(float x, float y, uint32_t* out_shell_cmd_id = nullptr);
    void Render(ID2D1DeviceContext* dc, ui::DCompHost& host, const core::ThemePalette& pal,
                IDWriteTextFormat* fmt_body, IDWriteTextFormat* fmt_small,
                IDWriteTextFormat* fmt_center) const;

private:
    void ResetSubmenu() noexcept;
    void OpenSubmenuForItem(int item_idx);
    void LayoutPopup(float x, float y, float win_w, float win_h);
    void LayoutSubmenu(int parent_idx);
};

} // namespace blink::app
