#pragma once

#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/FileGrouping.h"
#include "Blink/Core/Settings.h"
#include "Blink/FileOps/RecycleBinOps.h"
#include "Blink/UI/Animation.h"

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace blink::app {

struct PathCrumb {
    std::wstring label;
    std::wstring full_path;
};

struct PaneGroupSection {
    std::wstring key;
    std::wstring label;
    int order = 0;
    uint32_t total_count = 0;
    uint64_t total_bytes = 0;
    int first_vis_idx = 0;
    int vis_count = 0;
    bool collapsed = false;
};

struct FilePane {
    std::wstring current_path; // Empty = Home (This PC + Quick Access)
    std::wstring filter_text;
    std::wstring error_message;
    double last_load_ms = 0.0;
    bool is_loading = false;
    uint64_t load_generation = 0;

    std::vector<std::wstring> history;
    int history_index = -1;

    std::vector<core::FileEntry> entries;
    std::vector<std::wstring> entry_full_paths; // Non-empty in Global Search, Remote, or Recycle Bin view
    std::vector<ops::RecycleBinItem> recycle_items;
    bool is_search_view = false;
    uint32_t total_search_matches = 0;

    // Per-pane remote storage state (enables dual-pane Local <-> Remote drag/copy/paste)
    int remote_idx = -1;
    std::wstring remote_dir;
    int saved_remote_idx_before_search = -1;
    std::wstring saved_remote_dir_before_search;
    bool IsRemote() const noexcept { return remote_idx >= 0; }
    bool IsRecycleBin() const noexcept { return remote_idx < 0 && core::IsRecycleBinPath(current_path); }
    std::vector<uint32_t> visible_indices; // Indices into entries after filter (only expanded group items)
    std::vector<uint8_t> selected;         // Parallel to visible_indices

    // Grouping & Subfolder Size state
    core::GroupByMode group_by = core::GroupByMode::None;
    std::unordered_set<std::wstring> collapsed_groups;
    std::vector<PaneGroupSection> groups;
    std::unordered_set<std::wstring> known_sized_folders_lower;
    uint64_t max_entry_size_bytes = 0;

    // Layout metrics per visible item (for accurate keyboard scrolling across grouped / grid views)
    std::vector<float> vis_item_top;
    std::vector<float> vis_item_height;

    int focused_row = -1;
    int anchor_row = -1;

    core::SortField sort_field = core::SortField::Name;
    bool sort_asc = true;
    core::ViewMode view_mode = core::ViewMode::Details;

    ui::SpringFloat scroll_y;
    float max_scroll = 0.0f;
    static constexpr const wchar_t* kRemoteInlineDraftPath = L"__blink_remote_inline_draft__";

    bool preserve_scroll_next_load = false;
    float saved_scroll_y = 0.0f;
    int saved_focused_row = -1;
    std::wstring saved_focused_name_lower;
    std::unordered_set<std::wstring> saved_selected_names_lower;
    std::vector<std::wstring> pending_select_names;
    std::unordered_set<std::wstring> located_names_lower;
    uint64_t locate_anim_start_ms = 0;
    int pending_center_row = -1;
    ui::RectF viewport_rect{};

    void ClearLocatedHighlight() noexcept {
        located_names_lower.clear();
        locate_anim_start_ms = 0;
        pending_center_row = -1;
    }

    bool HasKnownFolderSize(const std::wstring& name_lower) const noexcept {
        return known_sized_folders_lower.find(name_lower) != known_sized_folders_lower.end();
    }
    bool AnyGroupCollapsed() const noexcept { return !collapsed_groups.empty(); }

    // State helpers
    std::wstring DisplayTitle() const;
    std::vector<PathCrumb> BuildBreadcrumbs() const;

    bool CanGoBack() const noexcept { return history_index > 0; }
    bool CanGoForward() const noexcept {
        return history_index >= 0 && history_index + 1 < static_cast<int>(history.size());
    }
    bool CanGoUp() const noexcept { return !current_path.empty(); }

    void PushHistory(const std::wstring& path);
    void ApplyListing(core::DirectoryListing listing, uint64_t generation);
    void ApplyRecycleBinItems(std::vector<ops::RecycleBinItem> items, double elapsed_ms, uint64_t generation);
    void SortRecycleEntries();
    void SetFilter(const std::wstring& query);
    void RebuildVisible();
    void RecomputeMaxEntrySize() noexcept;
    void ResortPreservingSelection();
    void ToggleSort(core::SortField field);
    void SetSort(core::SortField field, bool ascending);

    void SetGroupBy(core::GroupByMode mode);
    void ToggleGroupCollapsed(const std::wstring& group_key);
    void SetAllGroupsCollapsed(bool collapse);
    void SelectGroup(int group_idx, bool additive_toggle);
    bool IsGroupFullySelected(int group_idx) const noexcept;
    void EnsureUncollapsedForTargets(const std::unordered_set<std::wstring>& target_names_lower);

    void ClearSelection();
    void SelectAll();
    void ClickRow(int row, bool ctrl, bool shift);
    void MoveFocus(int delta, bool shift);
    void EnsureRowVisible(int row, float row_height, float viewport_height);

    void CaptureSelectionForReload();
    int UpsertLocalEntryAndFocus(core::FileEntry entry);
    int ApplyInPlaceLocalRename(const std::wstring& old_full_path,
                                const std::wstring& new_full_path,
                                const std::wstring& new_name);
    int InsertRemoteInlineDraft(bool is_folder, std::wstring& out_default_name);
    bool RemoveRemoteInlineDrafts();

    size_t SelectedCount() const;
    uint64_t SelectedTotalBytes() const;
    const core::FileEntry* EntryAtVisible(int vis_idx) const;
    std::wstring FullPathAtVisible(int vis_idx) const;
};

// Deterministic in-place inline filename editor bounds for Details/Compact, Grid, and PhotoWall views.
ui::RectF ComputeListInlineEditRect(const ui::RectF& row_rc,
                                    float icon_size,
                                    float name_right,
                                    const ui::RectF& viewport_rc) noexcept;
ui::RectF ComputeGridInlineEditRect(const ui::RectF& card_rc,
                                    float thumb_bottom,
                                    const ui::RectF& viewport_rc) noexcept;
ui::RectF ComputePhotoWallInlineEditRect(const ui::RectF& card_rc,
                                         const ui::RectF& viewport_rc) noexcept;

struct TabWorkspace {
    FilePane panes[2];
    bool split_mode = false;
    int active_pane = 0;

    FilePane& Active() noexcept { return panes[split_mode ? active_pane : 0]; }
    const FilePane& Active() const noexcept { return panes[split_mode ? active_pane : 0]; }
};

} // namespace blink::app
