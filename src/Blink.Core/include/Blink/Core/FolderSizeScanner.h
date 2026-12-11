#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace blink::core {

// Fast iterative recursive directory byte summer using FindFirstFileExW (FindExInfoBasic + LARGE_FETCH).
// Skips reparse points (junctions/symlinks) to prevent infinite loops or double-counting, and checks
// cancel_flag every 64 items for <0.5ms cancellation when navigating away.
uint64_t ComputeDirectoryTreeBytes(const std::wstring& dir_path,
                                   const std::atomic<bool>* cancel_flag = nullptr,
                                   uint32_t max_visited_entries = 400000,
                                   bool* out_completed = nullptr);

// Thread-safe bounded memory cache for computed subfolder byte totals.
class FolderSizeCache final {
public:
    FolderSizeCache() = default;

    // Looks up a cached folder size. Sets *out_is_fresh = true if dir_modified_ft matches
    // and the entry was verified within freshness_ms.
    bool TryGet(const std::wstring& dir_path,
                uint64_t dir_modified_ft,
                uint64_t& out_size_bytes,
                bool* out_is_fresh = nullptr,
                uint64_t freshness_ms = 60000) const;

    void Put(const std::wstring& dir_path, uint64_t dir_modified_ft, uint64_t size_bytes);

    // Invalidates a mutated directory and all of its ancestor directories up to the drive root.
    void InvalidatePathAndAncestors(const std::wstring& mutated_path);
    void Clear();
    size_t Size() const;

private:
    struct Entry {
        uint64_t size_bytes = 0;
        uint64_t dir_modified_ft = 0;
        uint64_t updated_tick_ms = 0;
    };

    mutable std::mutex mu_;
    std::unordered_map<std::wstring, Entry> entries_;
};

} // namespace blink::core
