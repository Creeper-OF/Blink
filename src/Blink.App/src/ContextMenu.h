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
    RunAsAdmin,
    OpenFileLocation,
    OpenInNewTab,
    OpenInNewWindow,
    QuickPreview,
    Cut,
    Copy,
    Paste,
    PasteClipboardImage,
    PasteClipboardText,
    Rename,
    DeleteRecycle,
    DeletePermanent,
    CopyPath,
    ExtractArchive,
    CompressToZip,
    NewFolder,
    NewTextFile,
    NewFromTemplate,
    RecycleRestore,
    RecycleRestoreAll,
    RecycleOpenOrigDir,
    RecycleDeletePerm,
    RecycleEmptyBin,
    Refresh,
    Undo,
    ToggleView,
    ToggleSplit,
    OpenTerminal,
    Properties,
    SystemMoreOptions,
    StaticShellVerb,
    ShellExtCommand,
    AddRemoteConnection,
    RemoteConnect,
    RemoteToggleMount,
    RemoteOpenMountedDrive,
    RemoteEdit,
    RemotePinFavorite,
    RemoteDelete,
    SidebarTogglePlace,
    SidebarOpenTarget,
    SidebarOpenTargetNewTab,
    SidebarPinTarget,
    SidebarHideTargetPlace,
    SidebarRemovePinned,
    SidebarPinCurrent,
    RemoteUploadFiles,
    RemoteDownloadTo,
    RemoteNewFolder,
    RemoteDeleteItem,
    ShareItem,
    DriveOpen,
    DriveShare,
    DriveFormat,
    DriveEject,
    DriveProperties,
    ViewDetails,
    ViewGrid,
    ViewCompact,
    ViewPhotoWall,
    SortByName,
    SortByModified,
    SortBySize,
    SortByType,
    SortAscending,
    SortDescending,
    ViewScopeSubtree,
    ViewScopeGlobal,
    ViewScopeResetCurrent,
    GroupByNone,
    GroupByDate,
    GroupByType,
    GroupBySize,
    GroupByInitial,
    ExpandAllGroups,
    CollapseAllGroups,
    ToggleFolderSizes,
    ToggleHiddenFiles,
    ToggleDetailColumn,
    PrefAppearance,
    PrefSettingsCenter,
    PrefShareCenter,
    PrefRemoteManager,
    PrefRebuildIndex,
    PrefToggleCloseTray,
    PrefToggleDefaultFm,
    PrefExitApp,
    TabNew,
    TabDuplicate,
    TabMoveToNewWindow,
    TabClose,
    TabCloseOthers,
    TabCloseRight,
    TabReopenClosed,
    SidebarTreeOpen,
    SidebarTreeOpenNewTab,
    SidebarTreeOpenNewWindow,
    SidebarTreeToggleExpand,
    SidebarTreePin,
    SidebarTreeTerminal,
    SidebarTreeShare,
    SidebarTreeProperties
};

struct CtxMenuItem {
    std::wstring icon;
    std::wstring label;
    std::wstring shortcut;
    CtxAction action = CtxAction::None;
    bool separator = false;
    bool danger = false;
    bool has_submenu = false;
    bool is_dynamic_ext_root = false;
    bool is_sidebar_places_root = false;
    bool is_new_file_root = false;
    bool is_group_by_root = false;
    bool is_sort_by_root = false;
    bool highlighted = false;
    uint32_t shell_cmd_id = 0;
    int shell_ext_idx = -1;
    ShellExtIcon ext_icon;
};

struct SubmenuAimTracker {
    bool anchor_valid = false;
    float anchor_x = 0.0f;
    float anchor_y = 0.0f;
    bool holding = false;
    float best_dist = 1e9f;
    uint64_t last_progress_ms = 0;

    void Reset() noexcept {
        anchor_valid = false;
        anchor_x = 0.0f;
        anchor_y = 0.0f;
        holding = false;
        best_dist = 1e9f;
        last_progress_ms = 0;
    }

    void SetAnchor(float x, float y) noexcept {
        anchor_valid = true;
        anchor_x = x;
        anchor_y = y;
        holding = false;
        best_dist = 1e9f;
        last_progress_ms = 0;
    }

    void ClearHold() noexcept {
        holding = false;
        best_dist = 1e9f;
        last_progress_ms = 0;
    }
};

struct CtxMenuState {
    static constexpr uint64_t kSubmenuAimHoldMs = 300;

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

    int current_group_by = 0;
    bool any_group_collapsed = false;
    int current_sort_field = 0;
    bool current_sort_asc = true;
    bool current_is_recycle_bin = false;
    bool current_has_view_override = false;

    // Instant cached static registry verbs (0ms, rendered on Frame 0)
    std::vector<StaticShellVerb> static_verbs;

    // Sidebar right-click context state (quick place toggle list & target info)
    bool sidebar_target_is_pinned = false;
    std::vector<std::pair<std::wstring, bool>> sidebar_place_toggles;

    // Dynamic COM shell extensions (Bandizip, Huorong, Win11 MSIX) loaded in background into "第三方扩展 ▸"
    bool shell_ext_loaded = false;
    std::vector<ShellExtItem> shell_ext_items;
    std::function<bool(int menu_pos, std::vector<ShellExtSubItem>&)> lazy_load_submenu;

    // Level-1 cascading submenu ("第三方扩展 ▸" / "排序方式 ▸" / "分组依据 ▸" / "新建文件 ▸")
    bool sub_open = false;
    int sub_parent_idx = -1;
    ui::RectF sub_popup_rect{};
    std::vector<CtxMenuItem> sub_items;
    std::vector<ui::RectF> sub_item_rects;
    int sub_hovered_item = -1;

    // Level-2 cascading submenu (e.g., "第三方扩展 ▸ Bandizip ▸ 压缩为...")
    bool sub2_open = false;
    int sub2_parent_idx = -1;
    ui::RectF sub2_popup_rect{};
    std::vector<CtxMenuItem> sub2_items;
    std::vector<ui::RectF> sub2_item_rects;
    int sub2_hovered_item = -1;

    float last_hover_x = 0.0f;
    float last_hover_y = 0.0f;

    void Close() noexcept {
        open = false;
        hovered_quick = -1;
        hovered_item = -1;
        ResetSubmenu();
        static_verbs.clear();
        shell_ext_loaded = false;
        shell_ext_items.clear();
        lazy_load_submenu = nullptr;
    }

    bool ContainsPoint(float x, float y) const noexcept {
        if (!open) return false;
        if (popup_rect.Contains(x, y)) return true;
        if (sub_open && sub_popup_rect.Contains(x, y)) return true;
        if (sub2_open && sub2_popup_rect.Contains(x, y)) return true;
        return false;
    }

    void OpenForItem(int pane_idx, float x, float y, float win_w, float win_h,
                     bool is_dir, bool is_archive,
                     std::vector<StaticShellVerb> static_ext = {},
                     bool include_dynamic_ext_entry = true,
                     bool is_search_view = false,
                     bool can_paste_image = false,
                     bool can_paste_text = false,
                     bool has_file_clip = false,
                     bool can_run_as_admin = false);
    void OpenForEmpty(int pane_idx, float x, float y, float win_w, float win_h,
                      std::vector<StaticShellVerb> static_ext = {},
                      bool include_dynamic_ext_entry = true,
                      bool can_paste_image = false,
                      bool can_paste_text = false,
                      bool has_file_clip = false,
                      int group_by_mode = 0,
                      bool has_collapsed_groups = false,
                      int sort_field = 0,
                      bool sort_asc = true,
                      bool has_view_override = false);
    void OpenForRecycleBinItem(int pane_idx, float x, float y, float win_w, float win_h);
    void OpenForRecycleBinEmpty(int pane_idx, float x, float y, float win_w, float win_h, bool has_items,
                                int sort_field = 1, bool sort_asc = false, bool has_view_override = false);
    void OpenForRemote(int remote_idx, float x, float y, float win_w, float win_h,
                       bool can_mount = false, const std::wstring& mounted_drive = L"");
    void OpenForRemoteItem(int pane_idx, float x, float y, float win_w, float win_h, bool is_dir,
                           bool can_paste_image = false, bool can_paste_text = false, bool has_file_clip = false,
                           size_t selected_count = 1);
    void OpenForRemoteEmpty(int pane_idx, float x, float y, float win_w, float win_h,
                            bool can_paste_image = false, bool can_paste_text = false, bool has_file_clip = false,
                            int group_by_mode = 0, bool has_collapsed_groups = false,
                            int sort_field = 0, bool sort_asc = true, bool has_view_override = false);
    void OpenForDrive(int drive_idx, float x, float y, float win_w, float win_h, bool can_format = true, bool can_eject = false);
    void OpenForHomeEmpty(int pane_idx, float x, float y, float win_w, float win_h);
    void OpenForSidebar(int target_idx, bool is_pinned, bool is_home_or_blank,
                        float x, float y, float win_w, float win_h,
                        std::vector<std::pair<std::wstring, bool>> place_toggles,
                        bool is_recycle_bin = false);
    void OpenForSidebarTreeNode(int tree_row_idx, bool is_expanded, bool is_known_empty, bool is_remote,
                                float x, float y, float win_w, float win_h);
    void OpenForViewDropdown(float x, float y, float win_w, float win_h, int view_mode, bool show_hidden,
                             int group_by_mode = 0, bool show_folder_sizes = true, bool has_collapsed_groups = false,
                             int sort_field = 0, bool sort_asc = true, bool is_recycle_bin = false,
                             bool has_view_override = false);
    void OpenForSortDropdown(float x, float y, float win_w, float win_h,
                             int sort_field, bool sort_asc, bool is_recycle_bin = false,
                             bool has_view_override = false);
    void OpenForColumnHeader(int pane_idx, float x, float y, float win_w, float win_h, uint32_t col_mask);
    void OpenForAppPrefs(float x, float y, float win_w, float win_h, int close_action, bool is_default_fm);
    void OpenForTab(int tab_idx, float x, float y, float win_w, float win_h, int tab_count, bool has_closed_tabs);

    // Stores background COM shell extensions WITHOUT mutating or jumping the main menu!
    bool SetDynamicShellExtItems(uint64_t gen, std::vector<ShellExtItem> ext_items);

    bool UpdateHover(float x, float y, uint64_t now_ms = 0);
    bool HasPendingAimSwitch() const noexcept;
    bool FlushExpiredAimSwitch(uint64_t now_ms = 0);
    CtxAction HitTestClick(float x, float y, uint32_t* out_shell_cmd_id = nullptr);
    void Render(ID2D1DeviceContext* dc, ui::DCompHost& host, const core::ThemePalette& pal,
                IDWriteTextFormat* fmt_body, IDWriteTextFormat* fmt_small,
                IDWriteTextFormat* fmt_center) const;

private:
    SubmenuAimTracker sub_aim_{};
    SubmenuAimTracker sub2_aim_{};

    void ResetSubmenu() noexcept;
    void ResetSub2() noexcept;
    bool ItemHasMainSubmenu(int item_idx) const noexcept;
    void OpenMainSubmenuForItem(int item_idx);
    void SeedSubmenuAimAnchor(int parent_idx) noexcept;
    void SeedSub2AimAnchor(int parent_sub_idx) noexcept;
    void OpenDynamicRootSubmenu(int item_idx);
    void OpenSidebarPlacesSubmenu(int item_idx);
    void OpenNewFileSubmenu(int item_idx);
    void OpenSortBySubmenu(int item_idx);
    void OpenGroupBySubmenu(int item_idx);
    void OpenSub2ForItem(int sub_idx);
    void LayoutPopup(float x, float y, float win_w, float win_h);
    void LayoutSubmenu(int parent_idx);
    void LayoutSub2(int sub_parent);
};

} // namespace blink::app
