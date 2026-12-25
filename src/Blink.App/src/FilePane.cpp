#include "FilePane.h"
#include "Blink/FileOps/FileOps.h"
#include "Blink/Remote/RemoteClient.h"

#include <algorithm>
#include <unordered_map>
#include <windows.h>

namespace blink::app {

std::wstring FilePane::DisplayTitle() const {
    if (current_path.empty() && !IsRemote()) return L"主页";
    if (IsRecycleBin()) return L"回收站";
    if (IsRemote()) {
        const std::wstring norm_r = remote::NormalizeRemotePath(remote_dir);
        if (norm_r.size() > 1) {
            const size_t sl = norm_r.find_last_of(L'/');
            if (sl != std::wstring::npos && sl + 1 < norm_r.size()) {
                return norm_r.substr(sl + 1);
            }
        }
        std::wstring host = current_path;
        const size_t scheme = host.find(L"://");
        if (scheme != std::wstring::npos) host.erase(0, scheme + 3);
        while (!host.empty() && (host.back() == L'/' || host.back() == L' ')) host.pop_back();
        const size_t sl = host.find(L'/');
        if (sl != std::wstring::npos) host.resize(sl);
        while (!host.empty() && host.back() == L' ') host.pop_back();
        if (!host.empty()) return host;
        return L"远端存储";
    }
    if (current_path.size() == 3 && current_path[1] == L':') {
        return L"磁盘 (" + current_path.substr(0, 2) + L")";
    }
    const size_t slash = current_path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash + 1 < current_path.size()) {
        return current_path.substr(slash + 1);
    }
    return current_path;
}

std::vector<PathCrumb> FilePane::BuildBreadcrumbs() const {
    std::vector<PathCrumb> crumbs;
    crumbs.push_back({L"主页", L""});
    if (current_path.empty()) return crumbs;
    if (IsRecycleBin()) {
        crumbs.push_back({L"回收站", core::kRecycleBinVirtualPath});
        return crumbs;
    }

    if (current_path.starts_with(L"\\\\")) {
        // UNC path: \\server\share\sub\dir
        size_t pos = 2;
        const size_t s1 = current_path.find(L'\\', pos);
        if (s1 == std::wstring::npos) {
            crumbs.push_back({current_path, current_path});
            return crumbs;
        }
        const size_t s2 = current_path.find(L'\\', s1 + 1);
        const std::wstring root = (s2 == std::wstring::npos)
            ? current_path
            : current_path.substr(0, s2);
        crumbs.push_back({root, root});
        if (s2 == std::wstring::npos) return crumbs;
        pos = s2 + 1;
        while (pos < current_path.size()) {
            const size_t next = current_path.find(L'\\', pos);
            const size_t end = (next == std::wstring::npos) ? current_path.size() : next;
            if (end > pos) {
                crumbs.push_back({current_path.substr(pos, end - pos), current_path.substr(0, end)});
            }
            if (next == std::wstring::npos) break;
            pos = next + 1;
        }
        return crumbs;
    }

    // Standard drive path: C:\Users\Name
    if (current_path.size() >= 2 && current_path[1] == L':') {
        const std::wstring drv = current_path.substr(0, 2) + L"\\";
        crumbs.push_back({current_path.substr(0, 2), drv});
        size_t pos = (current_path.size() > 3) ? 3 : current_path.size();
        while (pos < current_path.size()) {
            const size_t next = current_path.find(L'\\', pos);
            const size_t end = (next == std::wstring::npos) ? current_path.size() : next;
            if (end > pos) {
                crumbs.push_back({current_path.substr(pos, end - pos), current_path.substr(0, end)});
            }
            if (next == std::wstring::npos) break;
            pos = next + 1;
        }
    } else {
        crumbs.push_back({current_path, current_path});
    }
    return crumbs;
}

void FilePane::PushHistory(const std::wstring& path) {
    if (history_index >= 0 && history_index < static_cast<int>(history.size()) &&
        history[static_cast<size_t>(history_index)] == path) {
        return;
    }
    if (history_index + 1 < static_cast<int>(history.size())) {
        history.erase(history.begin() + history_index + 1, history.end());
    }
    history.push_back(path);
    if (history.size() > 64) {
        history.erase(history.begin());
    }
    history_index = static_cast<int>(history.size()) - 1;
}

void FilePane::RecomputeMaxEntrySize() noexcept {
    uint64_t mx = 0;
    for (const auto& e : entries) {
        if (e.size_bytes > mx) mx = e.size_bytes;
    }
    max_entry_size_bytes = mx;
}

void FilePane::ApplyListing(core::DirectoryListing listing, uint64_t generation) {
    if (generation != load_generation) return; // Stale async completion
    is_loading = false;
    last_load_ms = listing.elapsed_ms;
    error_message = std::move(listing.error_message);
    recycle_items.clear();
    known_sized_folders_lower.clear();
    entries = std::move(listing.entries);
    RecomputeMaxEntrySize();
    core::SortEntries(entries, sort_field, sort_asc, IsRemote() ? nullptr : &known_sized_folders_lower);
    RebuildVisible();

    if (preserve_scroll_next_load) {
        preserve_scroll_next_load = false;
        scroll_y.Snap(std::max(0.0f, saved_scroll_y));
        int restored_focus = -1;
        if (!saved_selected_names_lower.empty() || !saved_focused_name_lower.empty()) {
            for (size_t vi = 0; vi < visible_indices.size(); ++vi) {
                const auto& nl = entries[visible_indices[vi]].name_lower;
                if (saved_selected_names_lower.find(nl) != saved_selected_names_lower.end()) {
                    selected[vi] = 1;
                }
                if (!saved_focused_name_lower.empty() && nl == saved_focused_name_lower) {
                    restored_focus = static_cast<int>(vi);
                }
            }
        }
        if (restored_focus >= 0) {
            focused_row = restored_focus;
            anchor_row = restored_focus;
        } else if (saved_focused_row >= 0 && !visible_indices.empty()) {
            focused_row = std::clamp(saved_focused_row, 0, static_cast<int>(visible_indices.size()) - 1);
            anchor_row = focused_row;
        }
        saved_selected_names_lower.clear();
        saved_focused_name_lower.clear();
    } else {
        saved_selected_names_lower.clear();
        saved_focused_name_lower.clear();
        scroll_y.Snap(0.0f);
    }
}

void FilePane::SortRecycleEntries() {
    const size_t n = entries.size();
    if (n != recycle_items.size() || n == 0) return;
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t ia, size_t ib) {
        const auto& a = entries[ia];
        const auto& b = entries[ib];
        if (a.is_directory != b.is_directory) {
            return a.is_directory > b.is_directory;
        }
        int cmp = 0;
        switch (sort_field) {
            case core::SortField::Name:
                cmp = core::CompareNaturalNames(a.name, b.name);
                break;
            case core::SortField::Modified:
                cmp = (a.modified_ft < b.modified_ft) ? -1 : (a.modified_ft > b.modified_ft ? 1 : 0);
                break;
            case core::SortField::Type:
                cmp = core::CompareNaturalNames(recycle_items[ia].original_parent, recycle_items[ib].original_parent);
                if (cmp == 0) cmp = core::CompareNaturalNames(a.extension, b.extension);
                break;
            case core::SortField::Size:
                cmp = (a.size_bytes < b.size_bytes) ? -1 : (a.size_bytes > b.size_bytes ? 1 : 0);
                break;
        }
        if (cmp == 0) cmp = core::CompareNaturalNames(a.name, b.name);
        if (cmp == 0) return ia < ib;
        return sort_asc ? (cmp < 0) : (cmp > 0);
    });
    std::vector<core::FileEntry> sorted_e;
    std::vector<ops::RecycleBinItem> sorted_rb;
    std::vector<std::wstring> sorted_paths;
    sorted_e.reserve(n);
    sorted_rb.reserve(n);
    sorted_paths.reserve(n);
    for (size_t idx : order) {
        sorted_paths.push_back(recycle_items[idx].data_r_path);
        sorted_e.push_back(std::move(entries[idx]));
        sorted_rb.push_back(std::move(recycle_items[idx]));
    }
    entries = std::move(sorted_e);
    recycle_items = std::move(sorted_rb);
    entry_full_paths = std::move(sorted_paths);
}

void FilePane::ApplyRecycleBinItems(std::vector<ops::RecycleBinItem> items, double elapsed_ms, uint64_t generation) {
    if (generation != load_generation) return;
    is_loading = false;
    last_load_ms = elapsed_ms;
    error_message.clear();
    known_sized_folders_lower.clear();
    recycle_items = std::move(items);
    entries.clear();
    entry_full_paths.clear();
    entries.reserve(recycle_items.size());
    entry_full_paths.reserve(recycle_items.size());
    for (const auto& rb : recycle_items) {
        core::FileEntry e;
        e.name = rb.display_name;
        e.name_lower = core::ToLowerFast(rb.display_name);
        e.is_directory = rb.is_directory;
        e.size_bytes = rb.size_bytes;
        e.modified_ft = rb.deleted_ft;
        e.created_ft = rb.deleted_ft;
        if (!e.is_directory) {
            const size_t dot = e.name_lower.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                e.extension = e.name_lower.substr(dot + 1);
            }
        }
        e.category = core::ClassifyExtension(e.extension, e.is_directory);
        entries.push_back(std::move(e));
        entry_full_paths.push_back(rb.data_r_path);
    }
    RecomputeMaxEntrySize();
    SortRecycleEntries();
    RebuildVisible();
    if (preserve_scroll_next_load) {
        preserve_scroll_next_load = false;
        scroll_y.Snap(std::max(0.0f, saved_scroll_y));
        int restored_focus = -1;
        if (!saved_selected_names_lower.empty() || !saved_focused_name_lower.empty()) {
            for (size_t vi = 0; vi < visible_indices.size(); ++vi) {
                const auto& nl = entries[visible_indices[vi]].name_lower;
                if (saved_selected_names_lower.find(nl) != saved_selected_names_lower.end()) {
                    selected[vi] = 1;
                }
                if (!saved_focused_name_lower.empty() && nl == saved_focused_name_lower) {
                    restored_focus = static_cast<int>(vi);
                }
            }
        }
        if (restored_focus >= 0) {
            focused_row = restored_focus;
            anchor_row = restored_focus;
        } else if (saved_focused_row >= 0 && !visible_indices.empty()) {
            focused_row = std::clamp(saved_focused_row, 0, static_cast<int>(visible_indices.size()) - 1);
            anchor_row = focused_row;
        }
        saved_selected_names_lower.clear();
        saved_focused_name_lower.clear();
    } else {
        saved_selected_names_lower.clear();
        saved_focused_name_lower.clear();
        scroll_y.Snap(0.0f);
    }
}

void FilePane::SetFilter(const std::wstring& query) {
    if (filter_text == query) return;
    filter_text = query;
    scroll_y.Snap(0.0f);
    RebuildVisible();
}

void FilePane::RebuildVisible() {
    visible_indices.clear();
    groups.clear();
    vis_item_top.clear();
    vis_item_height.clear();

    const std::wstring needle = core::ToLowerFast(filter_text);
    std::vector<uint32_t> matched;
    matched.reserve(entries.size());
    const bool is_rb = IsRecycleBin() && recycle_items.size() == entries.size();
    for (uint32_t i = 0; i < static_cast<uint32_t>(entries.size()); ++i) {
        bool match = needle.empty() || core::ContainsCaseInsensitive(entries[i].name_lower, needle);
        if (!match && is_rb) {
            match = core::ContainsCaseInsensitive(core::ToLowerFast(recycle_items[i].original_parent), needle);
        }
        if (match) {
            matched.push_back(i);
        }
    }

    if (group_by == core::GroupByMode::None || matched.empty()) {
        visible_indices = std::move(matched);
    } else {
        FILETIME nft{};
        GetSystemTimeAsFileTime(&nft);
        const uint64_t now_ft = (static_cast<uint64_t>(nft.dwHighDateTime) << 32) | nft.dwLowDateTime;

        struct TempBucket {
            core::EntryGroupBucket meta;
            std::vector<uint32_t> raw_indices;
            uint64_t sum_bytes = 0;
        };
        std::vector<TempBucket> buckets;
        std::unordered_map<std::wstring, size_t> key_to_idx;
        buckets.reserve(16);

        for (uint32_t raw_i : matched) {
            const auto& e = entries[raw_i];
            const bool dir_sized = e.is_directory && HasKnownFolderSize(e.name_lower);
            auto bmeta = core::ComputeEntryGroupBucket(e, group_by, now_ft, dir_sized);
            auto it = key_to_idx.find(bmeta.key);
            if (it == key_to_idx.end()) {
                const size_t bidx = buckets.size();
                key_to_idx[bmeta.key] = bidx;
                TempBucket tb;
                tb.meta = std::move(bmeta);
                tb.raw_indices.push_back(raw_i);
                tb.sum_bytes = e.size_bytes;
                buckets.push_back(std::move(tb));
            } else {
                auto& tb = buckets[it->second];
                tb.raw_indices.push_back(raw_i);
                tb.sum_bytes += e.size_bytes;
            }
        }

        std::sort(buckets.begin(), buckets.end(), [](const TempBucket& a, const TempBucket& b) {
            if (a.meta.order != b.meta.order) return a.meta.order < b.meta.order;
            return a.meta.key < b.meta.key;
        });

        visible_indices.reserve(matched.size());
        groups.reserve(buckets.size());
        for (const auto& tb : buckets) {
            const bool is_col = (collapsed_groups.find(tb.meta.key) != collapsed_groups.end());
            PaneGroupSection sec;
            sec.key = tb.meta.key;
            sec.label = tb.meta.label;
            sec.order = tb.meta.order;
            sec.total_count = static_cast<uint32_t>(tb.raw_indices.size());
            sec.total_bytes = tb.sum_bytes;
            sec.first_vis_idx = static_cast<int>(visible_indices.size());
            sec.vis_count = is_col ? 0 : static_cast<int>(tb.raw_indices.size());
            sec.collapsed = is_col;
            if (!is_col) {
                visible_indices.insert(visible_indices.end(), tb.raw_indices.begin(), tb.raw_indices.end());
            }
            groups.push_back(std::move(sec));
        }
    }

    selected.assign(visible_indices.size(), 0);
    focused_row = visible_indices.empty() ? -1 : 0;
    anchor_row = focused_row;
}

void FilePane::ResortPreservingSelection() {
    const bool key_by_full_path = IsRecycleBin() || is_search_view;
    auto key_for_vis = [&](size_t vi) -> std::wstring {
        if (key_by_full_path) {
            const std::wstring fp = FullPathAtVisible(static_cast<int>(vi));
            if (!fp.empty()) return core::ToLowerFast(fp);
        }
        return entries[visible_indices[vi]].name_lower;
    };

    std::unordered_set<std::wstring> sel_keys;
    std::wstring focused_key;
    for (size_t vi = 0; vi < visible_indices.size() && vi < selected.size(); ++vi) {
        const std::wstring k = key_for_vis(vi);
        if (selected[vi]) sel_keys.insert(k);
        if (static_cast<int>(vi) == focused_row) focused_key = k;
    }

    RecomputeMaxEntrySize();
    if (IsRecycleBin()) {
        SortRecycleEntries();
    } else if (!is_search_view) {
        core::SortEntries(entries, sort_field, sort_asc, IsRemote() ? nullptr : &known_sized_folders_lower);
        if (IsRemote()) {
            entry_full_paths.clear();
            entry_full_paths.reserve(entries.size());
            std::wstring base = remote_dir;
            if (base.empty() || base.back() != L'/') base.push_back(L'/');
            for (const auto& e : entries) {
                entry_full_paths.push_back(base + e.name);
            }
        }
    }

    RebuildVisible();

    int new_focus = -1;
    for (size_t vi = 0; vi < visible_indices.size(); ++vi) {
        const std::wstring k = key_for_vis(vi);
        if (sel_keys.find(k) != sel_keys.end()) {
            selected[vi] = 1;
        }
        if (!focused_key.empty() && k == focused_key) {
            new_focus = static_cast<int>(vi);
        }
    }
    if (new_focus >= 0) {
        focused_row = new_focus;
        anchor_row = new_focus;
    }
}

void FilePane::ToggleSort(core::SortField field) {
    if (sort_field == field) {
        sort_asc = !sort_asc;
    } else {
        sort_field = field;
        sort_asc = (field != core::SortField::Size && field != core::SortField::Modified);
    }
    ResortPreservingSelection();
}

void FilePane::SetSort(core::SortField field, bool ascending) {
    if (sort_field == field && sort_asc == ascending) return;
    sort_field = field;
    sort_asc = ascending;
    ResortPreservingSelection();
}

void FilePane::SetGroupBy(core::GroupByMode mode) {
    if (group_by == mode) return;
    group_by = mode;
    collapsed_groups.clear();
    scroll_y.Snap(0.0f);
    ResortPreservingSelection();
}

void FilePane::ToggleGroupCollapsed(const std::wstring& group_key) {
    if (group_key.empty()) return;
    if (collapsed_groups.find(group_key) != collapsed_groups.end()) {
        collapsed_groups.erase(group_key);
    } else {
        collapsed_groups.insert(group_key);
    }
    ResortPreservingSelection();
}

void FilePane::SetAllGroupsCollapsed(bool collapse) {
    if (!collapse) {
        if (collapsed_groups.empty()) return;
        collapsed_groups.clear();
    } else {
        for (const auto& g : groups) {
            if (!g.key.empty()) collapsed_groups.insert(g.key);
        }
    }
    ResortPreservingSelection();
}

bool FilePane::IsGroupFullySelected(int group_idx) const noexcept {
    if (group_idx < 0 || group_idx >= static_cast<int>(groups.size())) return false;
    const auto& g = groups[static_cast<size_t>(group_idx)];
    if (g.collapsed || g.vis_count <= 0) return false;
    const int end_vi = std::min(static_cast<int>(selected.size()), g.first_vis_idx + g.vis_count);
    if (end_vi <= g.first_vis_idx) return false;
    for (int vi = g.first_vis_idx; vi < end_vi; ++vi) {
        if (!selected[static_cast<size_t>(vi)]) return false;
    }
    return true;
}

void FilePane::SelectGroup(int group_idx, bool additive_toggle) {
    if (group_idx < 0 || group_idx >= static_cast<int>(groups.size())) return;
    const auto& g = groups[static_cast<size_t>(group_idx)];
    if (g.collapsed) {
        // Uncollapse first, then select all items in this group!
        const std::wstring target_key = g.key;
        collapsed_groups.erase(target_key);
        ResortPreservingSelection();
        for (size_t k = 0; k < groups.size(); ++k) {
            if (groups[k].key == target_key) {
                SelectGroup(static_cast<int>(k), additive_toggle);
                return;
            }
        }
        return;
    }
    if (g.vis_count <= 0) return;

    const bool already_all = IsGroupFullySelected(group_idx);
    if (!additive_toggle) {
        ClearSelection();
    }
    const uint8_t fill_val = (additive_toggle && already_all) ? 0 : 1;
    const int end_vi = std::min(static_cast<int>(selected.size()), g.first_vis_idx + g.vis_count);
    for (int vi = g.first_vis_idx; vi < end_vi; ++vi) {
        selected[static_cast<size_t>(vi)] = fill_val;
    }
    if (fill_val == 1 && g.first_vis_idx < static_cast<int>(visible_indices.size())) {
        focused_row = g.first_vis_idx;
        anchor_row = g.first_vis_idx;
    }
}

void FilePane::EnsureUncollapsedForTargets(const std::unordered_set<std::wstring>& target_names_lower) {
    if (group_by == core::GroupByMode::None || collapsed_groups.empty() || target_names_lower.empty()) return;
    FILETIME nft{};
    GetSystemTimeAsFileTime(&nft);
    const uint64_t now_ft = (static_cast<uint64_t>(nft.dwHighDateTime) << 32) | nft.dwLowDateTime;

    bool any_erased = false;
    for (const auto& e : entries) {
        if (target_names_lower.find(e.name_lower) != target_names_lower.end()) {
            const bool dir_sized = e.is_directory && HasKnownFolderSize(e.name_lower);
            const auto b = core::ComputeEntryGroupBucket(e, group_by, now_ft, dir_sized);
            if (collapsed_groups.erase(b.key) > 0) {
                any_erased = true;
            }
        }
    }
    if (any_erased) {
        RebuildVisible();
    }
}

void FilePane::ClearSelection() {
    std::fill(selected.begin(), selected.end(), static_cast<uint8_t>(0));
}

void FilePane::SelectAll() {
    std::fill(selected.begin(), selected.end(), static_cast<uint8_t>(1));
}

void FilePane::ClickRow(int row, bool ctrl, bool shift) {
    const int n = static_cast<int>(visible_indices.size());
    if (row < 0 || row >= n) return;

    if (shift && anchor_row >= 0 && anchor_row < n) {
        if (!ctrl) ClearSelection();
        const int lo = std::min(anchor_row, row);
        const int hi = std::max(anchor_row, row);
        for (int i = lo; i <= hi; ++i) selected[static_cast<size_t>(i)] = 1;
        focused_row = row;
    } else if (ctrl) {
        selected[static_cast<size_t>(row)] = selected[static_cast<size_t>(row)] ? 0 : 1;
        focused_row = row;
        anchor_row = row;
    } else {
        ClearSelection();
        selected[static_cast<size_t>(row)] = 1;
        focused_row = row;
        anchor_row = row;
    }
}

void FilePane::MoveFocus(int delta, bool shift) {
    const int n = static_cast<int>(visible_indices.size());
    if (n == 0) return;
    const int next = std::clamp((focused_row < 0 ? 0 : focused_row) + delta, 0, n - 1);
    ClickRow(next, false, shift);
}

void FilePane::EnsureRowVisible(int row, float row_height, float viewport_height) {
    if (row < 0 || viewport_height <= 1.0f) return;
    float top = static_cast<float>(row) * row_height;
    float h = row_height;
    if (static_cast<size_t>(row) < vis_item_top.size() &&
        static_cast<size_t>(row) < vis_item_height.size() &&
        vis_item_height[static_cast<size_t>(row)] > 0.5f) {
        top = vis_item_top[static_cast<size_t>(row)];
        h = vis_item_height[static_cast<size_t>(row)];
    }
    const float bottom = top + h;
    if (top < scroll_y.target) {
        scroll_y.target = top;
    } else if (bottom > scroll_y.target + viewport_height) {
        scroll_y.target = std::max(0.0f, bottom - viewport_height);
    }
    scroll_y.target = std::clamp(scroll_y.target, 0.0f, max_scroll);
}

size_t FilePane::SelectedCount() const {
    size_t c = 0;
    for (uint8_t v : selected) c += v ? 1 : 0;
    return c;
}

uint64_t FilePane::SelectedTotalBytes() const {
    uint64_t total = 0;
    for (size_t i = 0; i < selected.size() && i < visible_indices.size(); ++i) {
        if (selected[i]) {
            total += entries[visible_indices[i]].size_bytes;
        }
    }
    return total;
}

const core::FileEntry* FilePane::EntryAtVisible(int vis_idx) const {
    if (vis_idx < 0 || vis_idx >= static_cast<int>(visible_indices.size())) return nullptr;
    return &entries[visible_indices[static_cast<size_t>(vis_idx)]];
}

std::wstring FilePane::FullPathAtVisible(int vis_idx) const {
    if (vis_idx < 0 || vis_idx >= static_cast<int>(visible_indices.size())) return {};
    const uint32_t raw_idx = visible_indices[static_cast<size_t>(vis_idx)];
    if ((is_search_view || IsRemote() || IsRecycleBin()) && raw_idx < entry_full_paths.size()) {
        return entry_full_paths[raw_idx];
    }
    return core::JoinPath(current_path, entries[raw_idx].name);
}

void FilePane::CaptureSelectionForReload() {
    saved_selected_names_lower.clear();
    saved_focused_name_lower.clear();
    for (size_t vi = 0; vi < visible_indices.size() && vi < selected.size(); ++vi) {
        const auto& nl = entries[visible_indices[vi]].name_lower;
        if (selected[vi]) {
            saved_selected_names_lower.insert(nl);
        }
        if (static_cast<int>(vi) == focused_row) {
            saved_focused_name_lower = nl;
        }
    }
}

int FilePane::UpsertLocalEntryAndFocus(core::FileEntry entry) {
    if (entry.name.empty()) return -1;
    if (entry.name_lower.empty()) entry.name_lower = core::ToLowerFast(entry.name);
    if (!filter_text.empty() &&
        !core::ContainsCaseInsensitive(entry.name_lower, core::ToLowerFast(filter_text))) {
        filter_text.clear();
    }
    const std::wstring match_low = entry.name_lower;
    bool replaced = false;
    if (!is_search_view && !IsRecycleBin()) {
        for (auto& ex : entries) {
            if (ex.name_lower == match_low) {
                ex = std::move(entry);
                replaced = true;
                break;
            }
        }
    }
    if (!replaced) {
        entries.push_back(std::move(entry));
    }
    RecomputeMaxEntrySize();
    if (!is_search_view && !IsRecycleBin()) {
        core::SortEntries(entries, sort_field, sort_asc, &known_sized_folders_lower);
    }
    EnsureUncollapsedForTargets({match_low});
    RebuildVisible();

    int found_vi = -1;
    std::fill(selected.begin(), selected.end(), static_cast<uint8_t>(0));
    for (size_t vi = 0; vi < visible_indices.size(); ++vi) {
        if (entries[visible_indices[vi]].name_lower == match_low) {
            selected[vi] = 1;
            found_vi = static_cast<int>(vi);
            break;
        }
    }
    if (found_vi >= 0) {
        focused_row = found_vi;
        anchor_row = found_vi;
        pending_center_row = found_vi;
    }
    return found_vi;
}

int FilePane::ApplyInPlaceLocalRename(const std::wstring& old_full_path,
                                      const std::wstring& new_full_path,
                                      const std::wstring& new_name) {
    if (new_name.empty()) return -1;
    const std::wstring old_norm_low = core::ToLowerFast(core::NormalizeDirectoryPath(old_full_path));
    const size_t sep = old_full_path.find_last_of(L"\\/");
    const std::wstring old_leaf_low = core::ToLowerFast(
        (sep != std::wstring::npos && sep + 1 < old_full_path.size()) ? old_full_path.substr(sep + 1) : old_full_path);
    const std::wstring new_low = core::ToLowerFast(new_name);

    bool updated = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        bool match = false;
        if (is_search_view && i < entry_full_paths.size()) {
            match = (core::ToLowerFast(core::NormalizeDirectoryPath(entry_full_paths[i])) == old_norm_low);
        } else {
            match = (entries[i].name_lower == old_leaf_low);
        }
        if (match) {
            auto& e = entries[i];
            e.name = new_name;
            e.name_lower = new_low;
            e.extension.clear();
            if (!e.is_directory) {
                const size_t dot = e.name_lower.find_last_of(L'.');
                if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                    e.extension = e.name_lower.substr(dot + 1);
                }
            }
            e.category = core::ClassifyExtension(e.extension, e.is_directory);
            if (i < entry_full_paths.size() && !new_full_path.empty()) {
                entry_full_paths[i] = new_full_path;
            }
            updated = true;
            break;
        }
    }
    if (!updated) return -1;

    if (!filter_text.empty() &&
        !core::ContainsCaseInsensitive(new_low, core::ToLowerFast(filter_text))) {
        filter_text.clear();
    }
    if (!is_search_view && !IsRecycleBin()) {
        core::SortEntries(entries, sort_field, sort_asc, &known_sized_folders_lower);
    }
    EnsureUncollapsedForTargets({new_low});
    RebuildVisible();

    int found_vi = -1;
    std::fill(selected.begin(), selected.end(), static_cast<uint8_t>(0));
    const std::wstring new_norm_low = core::ToLowerFast(core::NormalizeDirectoryPath(new_full_path));
    for (size_t vi = 0; vi < visible_indices.size(); ++vi) {
        const uint32_t raw_i = visible_indices[vi];
        const bool match = (is_search_view && raw_i < entry_full_paths.size() && !new_norm_low.empty())
            ? (core::ToLowerFast(core::NormalizeDirectoryPath(entry_full_paths[raw_i])) == new_norm_low)
            : (entries[raw_i].name_lower == new_low);
        if (match) {
            selected[vi] = 1;
            found_vi = static_cast<int>(vi);
            break;
        }
    }
    if (found_vi >= 0) {
        focused_row = found_vi;
        anchor_row = found_vi;
        pending_center_row = found_vi;
    }
    return found_vi;
}

int FilePane::InsertRemoteInlineDraft(bool is_folder, std::wstring& out_default_name) {
    RemoveRemoteInlineDrafts();

    const std::wstring base_default = is_folder ? L"新建文件夹" : L"新建文本文档.txt";
    out_default_name = ops::ResolveUniqueChildFileName(
        base_default, [&](const std::wstring& cand) {
            const std::wstring cl = core::ToLowerFast(cand);
            for (const auto& ex : entries) {
                const std::wstring ex_low = ex.name_lower.empty() ? core::ToLowerFast(ex.name) : ex.name_lower;
                if (ex_low == cl) return true;
            }
            return false;
        });

    const std::wstring draft_low = core::ToLowerFast(out_default_name);
    if (!filter_text.empty() &&
        !core::ContainsCaseInsensitive(draft_low, core::ToLowerFast(filter_text))) {
        filter_text.clear();
    }

    core::FileEntry draft;
    draft.name = out_default_name;
    draft.name_lower = draft_low;
    draft.is_directory = is_folder;
    if (!is_folder) {
        const size_t dot = draft.name_lower.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0 && dot + 1 < draft.name_lower.size()) {
            draft.extension = draft.name_lower.substr(dot + 1);
        }
    }
    draft.category = core::ClassifyExtension(draft.extension, is_folder);
    FILETIME nft{};
    GetSystemTimeAsFileTime(&nft);
    draft.modified_ft = (static_cast<uint64_t>(nft.dwHighDateTime) << 32) | nft.dwLowDateTime;
    draft.created_ft = draft.modified_ft;

    entries.push_back(std::move(draft));
    core::SortEntries(entries, sort_field, sort_asc, nullptr);

    std::wstring base = remote::NormalizeRemotePath(remote_dir);
    if (base.empty() || base.back() != L'/') base.push_back(L'/');
    entry_full_paths.clear();
    entry_full_paths.reserve(entries.size());
    for (const auto& en : entries) {
        if (en.name_lower == draft_low && en.is_directory == is_folder) {
            entry_full_paths.push_back(kRemoteInlineDraftPath);
        } else {
            entry_full_paths.push_back(base + en.name);
        }
    }

    EnsureUncollapsedForTargets({draft_low});
    RebuildVisible();

    int draft_vi = -1;
    std::fill(selected.begin(), selected.end(), static_cast<uint8_t>(0));
    for (size_t vi = 0; vi < visible_indices.size(); ++vi) {
        const uint32_t raw_i = visible_indices[vi];
        if (raw_i < entry_full_paths.size() && entry_full_paths[raw_i] == kRemoteInlineDraftPath) {
            selected[vi] = 1;
            draft_vi = static_cast<int>(vi);
            break;
        }
    }
    if (draft_vi >= 0) {
        focused_row = draft_vi;
        anchor_row = draft_vi;
        pending_center_row = draft_vi;
    }
    return draft_vi;
}

bool FilePane::RemoveRemoteInlineDrafts() {
    if (entry_full_paths.empty()) return false;
    bool has_draft = false;
    for (const auto& fp : entry_full_paths) {
        if (fp == kRemoteInlineDraftPath) {
            has_draft = true;
            break;
        }
    }
    if (!has_draft) return false;

    std::vector<core::FileEntry> kept_e;
    std::vector<std::wstring> kept_p;
    kept_e.reserve(entries.size());
    kept_p.reserve(entry_full_paths.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i < entry_full_paths.size() && entry_full_paths[i] == kRemoteInlineDraftPath) {
            continue;
        }
        kept_e.push_back(std::move(entries[i]));
        if (i < entry_full_paths.size()) {
            kept_p.push_back(std::move(entry_full_paths[i]));
        }
    }
    entries = std::move(kept_e);
    entry_full_paths = std::move(kept_p);
    RecomputeMaxEntrySize();
    RebuildVisible();
    return true;
}

ui::RectF ComputeListInlineEditRect(const ui::RectF& row_rc,
                                    float icon_size,
                                    float name_right,
                                    const ui::RectF& viewport_rc) noexcept {
    const float edit_l = row_rc.left + icon_size + 12.0f;
    const float vp_max_r = std::max(edit_l + 60.0f, viewport_rc.right - 4.0f);
    const float edit_r = std::min(vp_max_r, std::max(edit_l + 168.0f, name_right));
    const float top = std::min(row_rc.top + 1.0f, row_rc.bottom - 18.0f);
    const float bot = std::max(top + 20.0f, row_rc.bottom - 1.0f);
    return {edit_l, top, edit_r, bot};
}

ui::RectF ComputeGridInlineEditRect(const ui::RectF& card_rc,
                                    float thumb_bottom,
                                    const ui::RectF& viewport_rc) noexcept {
    const float cx = (card_rc.left + card_rc.right) * 0.5f;
    const float desired_w = std::max(card_rc.Width() + 14.0f, 128.0f);
    const float half_w = desired_w * 0.5f;
    float l = std::max(viewport_rc.left + 2.0f, cx - half_w);
    float r = std::min(viewport_rc.right - 2.0f, l + desired_w);
    l = std::max(viewport_rc.left + 2.0f, r - desired_w);
    const float avail_top = thumb_bottom + 1.0f;
    const float h = std::clamp(card_rc.bottom - avail_top - 1.0f, 23.0f, 28.0f);
    return {l, avail_top, std::max(l + 48.0f, r), avail_top + h};
}

ui::RectF ComputePhotoWallInlineEditRect(const ui::RectF& card_rc,
                                         const ui::RectF& viewport_rc) noexcept {
    const float cx = (card_rc.left + card_rc.right) * 0.5f;
    const float desired_w = std::max(card_rc.Width() - 6.0f, 132.0f);
    float l = std::max(viewport_rc.left + 2.0f, cx - desired_w * 0.5f);
    float r = std::min(viewport_rc.right - 2.0f, l + desired_w);
    l = std::max(viewport_rc.left + 2.0f, r - desired_w);
    const float bot = card_rc.bottom - 3.0f;
    const float top = bot - 24.0f;
    return {l, top, std::max(l + 48.0f, r), bot};
}

} // namespace blink::app
