#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace blink::core {

struct SubdirEntry {
    std::wstring name;
    std::wstring name_lower;
    std::wstring full_path; // Full local path (e.g. "D:\\Projects\\Blink") or normalized remote path ("/Media/Anime")
    bool is_hidden = false;
    bool is_reparse = false;
};

// Fast directory-only Win32 enumeration (FindExSearchLimitToDirectories + FIND_FIRST_EX_LARGE_FETCH).
// Automatically skips super-hidden OS volume metadata ($Recycle.Bin, System Volume Information) while honoring show_hidden.
std::vector<SubdirEntry> EnumerateSubdirectories(const std::wstring& dir_path, bool show_hidden = true);

enum class SidebarToggleAction : uint8_t {
    Collapsed = 0,
    ExpandedCached = 1,
    NeedsAsyncLoad = 2
};

struct FlatSidebarTreeItem {
    std::wstring scope_id;   // Section root scope (e.g. "P:d:\\work", "D:c:\\", "Q:c:\\users\\me\\desktop")
    std::wstring node_key;   // Scoped unique node key
    std::wstring name;       // Leaf folder display name
    std::wstring full_path;  // Full local or remote directory path
    int depth = 1;           // Nesting level under section root (1..12)
    int remote_idx = -1;     // -1 for local filesystem, >= 0 for remote storage profile index
    bool expanded = false;
    bool loading = false;
    bool known_empty = false;
    bool is_hidden = false;
    bool is_reparse = false;
    bool is_last_sibling = false;
};

struct ExpandedSidebarNodeInfo {
    std::wstring node_key;
    std::wstring canonical_path;
    int remote_idx = -1;
};

class SidebarTreeState final {
public:
    static constexpr int kMaxDepth = 12;

    static std::wstring NormalizeKeyPath(const std::wstring& path, bool is_remote);
    static std::wstring MakeNodeKey(const std::wstring& scope_id, const std::wstring& path, bool is_remote = false);

    bool IsExpanded(const std::wstring& node_key) const noexcept;
    bool IsLoading(const std::wstring& node_key) const noexcept;
    bool IsKnownEmpty(const std::wstring& node_key) const noexcept;

    // Toggles expand/collapse state for node_key.
    // When force_reload is true (or children have never been loaded, or node was previously known_empty),
    // returns NeedsAsyncLoad and outputs generation.
    SidebarToggleAction ToggleNode(const std::wstring& node_key,
                                   const std::wstring& canonical_path,
                                   int remote_idx,
                                   uint64_t& out_generation,
                                   bool force_reload = false);

    // Marks an already-expanded node for background refresh without collapsing it.
    bool BeginRefreshIfExpanded(const std::wstring& node_key,
                                uint64_t& out_generation,
                                std::wstring* out_canonical_path = nullptr,
                                int* out_remote_idx = nullptr);

    // Applies asynchronously enumerated child subdirectories if generation still matches.
    bool ApplyLoadedChildren(const std::wstring& node_key,
                             uint64_t generation,
                             std::vector<SubdirEntry> children);

    // Finds all currently expanded node keys displaying the given local or remote directory path.
    std::vector<std::wstring> FindExpandedKeysForLocalPath(const std::wstring& local_dir) const;
    std::vector<std::wstring> FindExpandedKeysForRemotePath(int remote_idx, const std::wstring& remote_dir) const;

    // Invalidates cached/known_empty state for non-expanded nodes matching path so newly created subfolders show chevrons.
    void InvalidateCachedPath(const std::wstring& path, int remote_idx) noexcept;

    // Returns all currently expanded nodes across all scopes (for global refresh / show_hidden toggle).
    std::vector<ExpandedSidebarNodeInfo> GetExpandedNodes() const;

    void ClearAll() noexcept { nodes_.clear(); }
    void InvalidateAllLoadedChildren() noexcept;

    // Appends flattened visible descendant rows when the root node for (scope_id, root_path) is expanded.
    void AppendFlattenedChildren(const std::wstring& scope_id,
                                 const std::wstring& root_path,
                                 int remote_idx,
                                 std::vector<FlatSidebarTreeItem>& out) const;

private:
    struct NodeRecord {
        std::wstring canonical_path;
        std::wstring norm_path_key;
        int remote_idx = -1;
        bool expanded = false;
        bool loading = false;
        bool loaded = false;
        bool known_empty = false;
        uint64_t generation = 0;
        std::vector<SubdirEntry> children;
    };

    void AppendRecursive(const std::wstring& scope_id,
                         const NodeRecord& parent_rec,
                         int depth,
                         int remote_idx,
                         std::vector<FlatSidebarTreeItem>& out) const;

    std::unordered_map<std::wstring, NodeRecord> nodes_;
};

} // namespace blink::core
