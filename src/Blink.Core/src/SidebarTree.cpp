#include "Blink/Core/SidebarTree.h"
#include "Blink/Core/FileBrowser.h"

#include <windows.h>
#include <algorithm>

namespace blink::core {

namespace {

bool IsSuperHiddenSystemVolumeFolder(const std::wstring& name_lower, DWORD attrs) {
    const bool super_hidden = ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0) && ((attrs & FILE_ATTRIBUTE_SYSTEM) != 0);
    if (!super_hidden) return false;
    return name_lower == L"$recycle.bin" ||
           name_lower == L"system volume information" ||
           name_lower == L"config.msi" ||
           name_lower == L"$winreagent" ||
           name_lower == L"recovery" ||
           name_lower == L"documents and settings";
}

std::wstring NormalizeRemoteKeyPath(const std::wstring& raw) {
    const std::wstring s = raw.empty() ? L"/" : raw;
    std::wstring norm;
    norm.reserve(s.size() + 1);
    for (wchar_t ch : s) {
        if (ch == L'\\') ch = L'/';
        if (ch == L'/' && !norm.empty() && norm.back() == L'/') continue;
        norm.push_back(ch);
    }
    if (norm.empty() || norm.front() != L'/') {
        if (norm == L"." || norm == L"./") return L"/";
        norm.insert(norm.begin(), L'/');
    }
    while (norm.size() > 1 && norm.back() == L'/') norm.pop_back();
    return norm;
}

} // namespace

std::vector<SubdirEntry> EnumerateSubdirectories(const std::wstring& dir_path, bool show_hidden) {
    std::vector<SubdirEntry> result;
    const std::wstring norm = NormalizeDirectoryPath(dir_path);
    if (norm.empty() || IsRecycleBinPath(norm)) return result;

    const std::wstring search_pattern = JoinPath(norm, L"*");
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(
        search_pattern.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchLimitToDirectories,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return result;

    constexpr size_t kMaxSidebarSubdirs = 1000;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        const bool is_hidden = (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        if (!show_hidden && is_hidden) continue;

        std::wstring name(fd.cFileName);
        std::wstring name_low = ToLowerFast(name);
        if (IsSuperHiddenSystemVolumeFolder(name_low, fd.dwFileAttributes)) continue;

        SubdirEntry e;
        e.full_path = JoinPath(norm, name);
        e.name = std::move(name);
        e.name_lower = std::move(name_low);
        e.is_hidden = is_hidden;
        e.is_reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        result.push_back(std::move(e));
        if (result.size() >= kMaxSidebarSubdirs) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(result.begin(), result.end(), [](const SubdirEntry& a, const SubdirEntry& b) {
        return CompareNaturalNames(a.name, b.name) < 0;
    });
    return result;
}

std::wstring SidebarTreeState::NormalizeKeyPath(const std::wstring& path, bool is_remote) {
    if (is_remote) {
        return NormalizeRemoteKeyPath(path);
    }
    return ToLowerFast(ExpandLocalShortPath(path));
}

std::wstring SidebarTreeState::MakeNodeKey(const std::wstring& scope_id,
                                           const std::wstring& path,
                                           bool is_remote) {
    return scope_id + L"|" + NormalizeKeyPath(path, is_remote);
}

bool SidebarTreeState::IsExpanded(const std::wstring& node_key) const noexcept {
    auto it = nodes_.find(node_key);
    return it != nodes_.end() && it->second.expanded;
}

bool SidebarTreeState::IsLoading(const std::wstring& node_key) const noexcept {
    auto it = nodes_.find(node_key);
    return it != nodes_.end() && it->second.loading;
}

bool SidebarTreeState::IsKnownEmpty(const std::wstring& node_key) const noexcept {
    auto it = nodes_.find(node_key);
    return it != nodes_.end() && it->second.loaded && it->second.known_empty;
}

SidebarToggleAction SidebarTreeState::ToggleNode(const std::wstring& node_key,
                                                 const std::wstring& canonical_path,
                                                 int remote_idx,
                                                 uint64_t& out_generation,
                                                 bool force_reload) {
    auto& rec = nodes_[node_key];
    rec.canonical_path = (remote_idx >= 0) ? NormalizeRemoteKeyPath(canonical_path)
                                           : NormalizeDirectoryPath(canonical_path);
    rec.norm_path_key = NormalizeKeyPath(rec.canonical_path, remote_idx >= 0);
    rec.remote_idx = remote_idx;

    if (rec.expanded && !force_reload) {
        rec.expanded = false;
        rec.loading = false;
        out_generation = rec.generation;
        return SidebarToggleAction::Collapsed;
    }

    rec.expanded = true;
    if (rec.loaded && !rec.known_empty && !force_reload) {
        out_generation = rec.generation;
        return SidebarToggleAction::ExpandedCached;
    }

    rec.known_empty = false;
    rec.loading = true;
    out_generation = ++rec.generation;
    return SidebarToggleAction::NeedsAsyncLoad;
}

bool SidebarTreeState::BeginRefreshIfExpanded(const std::wstring& node_key,
                                              uint64_t& out_generation,
                                              std::wstring* out_canonical_path,
                                              int* out_remote_idx) {
    auto it = nodes_.find(node_key);
    if (it == nodes_.end() || !it->second.expanded) return false;
    it->second.loading = true;
    out_generation = ++it->second.generation;
    if (out_canonical_path) *out_canonical_path = it->second.canonical_path;
    if (out_remote_idx) *out_remote_idx = it->second.remote_idx;
    return true;
}

bool SidebarTreeState::ApplyLoadedChildren(const std::wstring& node_key,
                                           uint64_t generation,
                                           std::vector<SubdirEntry> children) {
    auto it = nodes_.find(node_key);
    if (it == nodes_.end() || it->second.generation != generation) return false;
    it->second.loading = false;
    it->second.loaded = true;
    it->second.known_empty = children.empty();
    it->second.children = std::move(children);
    if (it->second.known_empty) {
        it->second.expanded = false;
    }
    return true;
}

std::vector<std::wstring> SidebarTreeState::FindExpandedKeysForLocalPath(const std::wstring& local_dir) const {
    std::vector<std::wstring> keys;
    const std::wstring target = NormalizeKeyPath(local_dir, false);
    if (target.empty()) return keys;
    for (const auto& [k, rec] : nodes_) {
        if (rec.expanded && rec.remote_idx < 0 && rec.norm_path_key == target) {
            keys.push_back(k);
        }
    }
    return keys;
}

std::vector<std::wstring> SidebarTreeState::FindExpandedKeysForRemotePath(int remote_idx,
                                                                          const std::wstring& remote_dir) const {
    std::vector<std::wstring> keys;
    if (remote_idx < 0) return keys;
    const std::wstring target = NormalizeKeyPath(remote_dir, true);
    for (const auto& [k, rec] : nodes_) {
        if (rec.expanded && rec.remote_idx == remote_idx && rec.norm_path_key == target) {
            keys.push_back(k);
        }
    }
    return keys;
}

void SidebarTreeState::InvalidateCachedPath(const std::wstring& path, int remote_idx) noexcept {
    const std::wstring target = NormalizeKeyPath(path, remote_idx >= 0);
    if (target.empty()) return;
    for (auto& [k, rec] : nodes_) {
        const bool same_kind = (remote_idx < 0) ? (rec.remote_idx < 0) : (rec.remote_idx == remote_idx);
        if (same_kind && rec.norm_path_key == target && !rec.expanded) {
            rec.loaded = false;
            rec.known_empty = false;
            rec.children.clear();
        }
    }
}

std::vector<ExpandedSidebarNodeInfo> SidebarTreeState::GetExpandedNodes() const {
    std::vector<ExpandedSidebarNodeInfo> out;
    for (const auto& [k, rec] : nodes_) {
        if (rec.expanded && !rec.canonical_path.empty()) {
            out.push_back({k, rec.canonical_path, rec.remote_idx});
        }
    }
    return out;
}

void SidebarTreeState::InvalidateAllLoadedChildren() noexcept {
    for (auto& [k, rec] : nodes_) {
        rec.loaded = false;
        rec.known_empty = false;
    }
}

void SidebarTreeState::AppendFlattenedChildren(const std::wstring& scope_id,
                                               const std::wstring& root_path,
                                               int remote_idx,
                                               std::vector<FlatSidebarTreeItem>& out) const {
    const std::wstring root_key = MakeNodeKey(scope_id, root_path, remote_idx >= 0);
    auto it = nodes_.find(root_key);
    if (it == nodes_.end() || !it->second.expanded || it->second.children.empty()) return;
    AppendRecursive(scope_id, it->second, 1, remote_idx, out);
}

void SidebarTreeState::AppendRecursive(const std::wstring& scope_id,
                                       const NodeRecord& parent_rec,
                                       int depth,
                                       int remote_idx,
                                       std::vector<FlatSidebarTreeItem>& out) const {
    if (depth > kMaxDepth) return;
    const size_t n = parent_rec.children.size();
    for (size_t i = 0; i < n; ++i) {
        const auto& ch = parent_rec.children[i];
        const std::wstring ch_key = MakeNodeKey(scope_id, ch.full_path, remote_idx >= 0);
        const auto ch_it = nodes_.find(ch_key);
        const bool ch_exp = (ch_it != nodes_.end() && ch_it->second.expanded);
        const bool ch_load = (ch_it != nodes_.end() && ch_it->second.loading);
        const bool ch_empty = (ch_it != nodes_.end() && ch_it->second.loaded && ch_it->second.known_empty);

        FlatSidebarTreeItem row;
        row.scope_id = scope_id;
        row.node_key = ch_key;
        row.name = ch.name;
        row.full_path = ch.full_path;
        row.depth = depth;
        row.remote_idx = remote_idx;
        row.expanded = ch_exp;
        row.loading = ch_load;
        row.known_empty = ch_empty;
        row.is_hidden = ch.is_hidden;
        row.is_reparse = ch.is_reparse;
        row.is_last_sibling = (i + 1 == n);
        out.push_back(std::move(row));

        if (ch_exp && ch_it != nodes_.end() && !ch_it->second.children.empty()) {
            AppendRecursive(scope_id, ch_it->second, depth + 1, remote_idx, out);
        }
    }
}

} // namespace blink::core
