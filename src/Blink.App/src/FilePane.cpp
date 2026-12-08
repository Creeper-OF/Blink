#include "FilePane.h"

#include <algorithm>

namespace blink::app {

std::wstring FilePane::DisplayTitle() const {
    if (current_path.empty()) return L"主页";
    if (current_path.size() == 3 && current_path[1] == L':') {
        return L"磁盘 (" + current_path.substr(0, 2) + L")";
    }
    const size_t slash = current_path.find_last_of(L'\\');
    if (slash != std::wstring::npos && slash + 1 < current_path.size()) {
        return current_path.substr(slash + 1);
    }
    return current_path;
}

std::vector<PathCrumb> FilePane::BuildBreadcrumbs() const {
    std::vector<PathCrumb> crumbs;
    crumbs.push_back({L"主页", L""});
    if (current_path.empty()) return crumbs;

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

void FilePane::ApplyListing(core::DirectoryListing listing, uint64_t generation) {
    if (generation != load_generation) return; // Stale async completion
    is_loading = false;
    last_load_ms = listing.elapsed_ms;
    error_message = std::move(listing.error_message);
    entries = std::move(listing.entries);
    core::SortEntries(entries, sort_field, sort_asc);
    RebuildVisible();

    if (preserve_scroll_next_load) {
        preserve_scroll_next_load = false;
        scroll_y.Snap(std::max(0.0f, saved_scroll_y));
        if (saved_focused_row >= 0 && !visible_indices.empty()) {
            focused_row = std::clamp(saved_focused_row, 0, static_cast<int>(visible_indices.size()) - 1);
            anchor_row = focused_row;
        }
    } else {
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
    const std::wstring needle = core::ToLowerFast(filter_text);
    visible_indices.reserve(entries.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(entries.size()); ++i) {
        if (needle.empty() || core::ContainsCaseInsensitive(entries[i].name_lower, needle)) {
            visible_indices.push_back(i);
        }
    }
    selected.assign(visible_indices.size(), 0);
    focused_row = visible_indices.empty() ? -1 : 0;
    anchor_row = focused_row;
}

void FilePane::ToggleSort(core::SortField field) {
    if (sort_field == field) {
        sort_asc = !sort_asc;
    } else {
        sort_field = field;
        sort_asc = true;
    }
    core::SortEntries(entries, sort_field, sort_asc);
    if (IsRemote()) {
        entry_full_paths.clear();
        entry_full_paths.reserve(entries.size());
        std::wstring base = remote_dir;
        if (base.empty() || base.back() != L'/') base.push_back(L'/');
        for (const auto& e : entries) {
            entry_full_paths.push_back(base + e.name);
        }
    }
    RebuildVisible();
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
    const float top = static_cast<float>(row) * row_height;
    const float bottom = top + row_height;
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
    if ((is_search_view || IsRemote()) && raw_idx < entry_full_paths.size()) {
        return entry_full_paths[raw_idx];
    }
    return core::JoinPath(current_path, entries[raw_idx].name);
}

} // namespace blink::app
