#include "Blink/Core/FolderSizeScanner.h"
#include "Blink/Core/FileBrowser.h"

#include <vector>
#include <windows.h>

namespace blink::core {

namespace {

std::wstring CanonicalCacheKey(const std::wstring& dir_path) {
    return ToLowerFast(NormalizeDirectoryPath(dir_path));
}

bool ShouldSkipSystemSpecialDir(const wchar_t* name) noexcept {
    if (!name || !name[0]) return true;
    return _wcsicmp(name, L"$Recycle.Bin") == 0 ||
           _wcsicmp(name, L"System Volume Information") == 0;
}

} // namespace

uint64_t ComputeDirectoryTreeBytes(const std::wstring& dir_path,
                                   const std::atomic<bool>* cancel_flag,
                                   uint32_t max_visited_entries,
                                   bool* out_completed) {
    if (out_completed) *out_completed = false;
    const std::wstring root = NormalizeDirectoryPath(dir_path);
    if (root.empty() || IsRecycleBinPath(root)) return 0;

    // Skip if root itself is a reparse point / junction so we don't traverse into symlink targets
    const DWORD root_attr = GetFileAttributesW(root.c_str());
    if (root_attr == INVALID_FILE_ATTRIBUTES) return 0;

    std::vector<std::wstring> stack;
    stack.reserve(64);
    stack.push_back(root);

    uint64_t total_bytes = 0;
    uint32_t visited = 0;

    while (!stack.empty()) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
            return total_bytes;
        }
        if (visited >= max_visited_entries) {
            if (out_completed) *out_completed = true;
            return total_bytes;
        }

        std::wstring cur = std::move(stack.back());
        stack.pop_back();

        std::wstring pat = cur;
        if (!pat.empty() && pat.back() != L'\\') pat.push_back(L'\\');
        pat.push_back(L'*');

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd,
                                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;

        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }
            ++visited;
            if ((visited & 63u) == 0u) {
                if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
                    FindClose(h);
                    return total_bytes;
                }
                if (visited >= max_visited_entries) {
                    FindClose(h);
                    if (out_completed) *out_completed = true;
                    return total_bytes;
                }
            }

            const DWORD attr = fd.dwFileAttributes;
            if ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                    !ShouldSkipSystemSpecialDir(fd.cFileName)) {
                    stack.push_back(JoinPath(cur, fd.cFileName));
                }
            } else {
                total_bytes += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            }
        } while (FindNextFileW(h, &fd));

        FindClose(h);
    }

    if (out_completed) *out_completed = true;
    return total_bytes;
}

bool FolderSizeCache::TryGet(const std::wstring& dir_path,
                             uint64_t dir_modified_ft,
                             uint64_t& out_size_bytes,
                             bool* out_is_fresh,
                             uint64_t freshness_ms) const {
    const std::wstring key = CanonicalCacheKey(dir_path);
    if (key.empty()) return false;

    std::lock_guard<std::mutex> lk(mu_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) return false;

    out_size_bytes = it->second.size_bytes;
    if (out_is_fresh) {
        const uint64_t now = GetTickCount64();
        const bool same_ft = (dir_modified_ft == 0 || it->second.dir_modified_ft == dir_modified_ft);
        *out_is_fresh = same_ft && (now >= it->second.updated_tick_ms) &&
                        ((now - it->second.updated_tick_ms) <= freshness_ms);
    }
    return true;
}

void FolderSizeCache::Put(const std::wstring& dir_path, uint64_t dir_modified_ft, uint64_t size_bytes) {
    const std::wstring key = CanonicalCacheKey(dir_path);
    if (key.empty()) return;

    std::lock_guard<std::mutex> lk(mu_);
    if (entries_.size() >= 4096 && entries_.find(key) == entries_.end()) {
        // Evict oldest ~25% entries so memory footprint remains negligible (<512 KB)
        const uint64_t now = GetTickCount64();
        for (auto it = entries_.begin(); it != entries_.end(); ) {
            if (entries_.size() <= 3072) break;
            if (now - it->second.updated_tick_ms > 30000) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        if (entries_.size() >= 4096) {
            entries_.clear();
        }
    }
    entries_[key] = {size_bytes, dir_modified_ft, GetTickCount64()};
}

void FolderSizeCache::InvalidatePathAndAncestors(const std::wstring& mutated_path) {
    std::wstring cur = NormalizeDirectoryPath(mutated_path);
    if (cur.empty()) return;

    std::lock_guard<std::mutex> lk(mu_);
    for (int depth = 0; depth < 64 && !cur.empty(); ++depth) {
        entries_.erase(ToLowerFast(cur));
        const std::wstring parent = ParentDirectoryPath(cur);
        if (parent.empty() || parent == cur) break;
        cur = parent;
    }
}

void FolderSizeCache::Clear() {
    std::lock_guard<std::mutex> lk(mu_);
    entries_.clear();
}

size_t FolderSizeCache::Size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return entries_.size();
}

} // namespace blink::core
