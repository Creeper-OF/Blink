#include "Blink/Remote/RemoteClient.h"
#include "RemoteInternal.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <shlobj.h>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace blink::remote {

namespace {

std::wstring LowerAscii(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

uint64_t Fnv1a64Wide(const std::wstring& s) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : s) {
        h ^= static_cast<uint64_t>(ch & 0xFF);
        h *= 1099511628211ULL;
        h ^= static_cast<uint64_t>((ch >> 8) & 0xFF);
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring BlinkAppDataDir() {
    PWSTR local = nullptr;
    std::wstring dir = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        dir = local;
        CoTaskMemFree(local);
    }
    dir += L"\\BlinkV2";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring SavedStoreFilePath() {
    return BlinkAppDataDir() + L"\\remote_saved.dat";
}

void WriteU32(std::ofstream& out, uint32_t v) { out.write(reinterpret_cast<const char*>(&v), sizeof(v)); }
void WriteU64(std::ofstream& out, uint64_t v) { out.write(reinterpret_cast<const char*>(&v), sizeof(v)); }
void WriteStr(std::ofstream& out, const std::wstring& w) {
    const std::string u = detail::WideToUtf8(w);
    WriteU32(out, static_cast<uint32_t>(u.size()));
    if (!u.empty()) out.write(u.data(), static_cast<std::streamsize>(u.size()));
}

bool ReadU32(std::ifstream& in, uint32_t& v) { return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v))); }
bool ReadU64(std::ifstream& in, uint64_t& v) { return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), sizeof(v))); }
bool ReadStr(std::ifstream& in, std::wstring& w) {
    uint32_t len = 0;
    if (!ReadU32(in, len) || len > 1024 * 1024) return false;
    std::string u(len, '\0');
    if (len > 0 && !in.read(u.data(), static_cast<std::streamsize>(len))) return false;
    w = detail::Utf8ToWide(u);
    return true;
}

constexpr uint32_t kSavedMagic = 0x31535242u; // "BRS1"

struct SavedRemoteRecord {
    uint64_t remote_size = 0;
    uint64_t remote_modified_ft = 0;
    std::wstring local_path;
    uint64_t local_size = 0;
    uint64_t local_write_ft = 0;
};

std::mutex g_saved_mu;
bool g_saved_loaded = false;
std::unordered_map<std::wstring, SavedRemoteRecord> g_saved_map;

void EnsureSavedLoadedLocked() {
    if (g_saved_loaded) return;
    g_saved_loaded = true;

    std::ifstream in(SavedStoreFilePath(), std::ios::binary);
    if (!in) return;

    uint32_t magic = 0, count = 0;
    if (!ReadU32(in, magic) || magic != kSavedMagic || !ReadU32(in, count)) return;
    if (count > 200000) return;

    for (uint32_t i = 0; i < count; ++i) {
        std::wstring key;
        SavedRemoteRecord rec;
        if (!ReadStr(in, key) ||
            !ReadU64(in, rec.remote_size) ||
            !ReadU64(in, rec.remote_modified_ft) ||
            !ReadStr(in, rec.local_path) ||
            !ReadU64(in, rec.local_size) ||
            !ReadU64(in, rec.local_write_ft)) {
            break;
        }
        g_saved_map[std::move(key)] = std::move(rec);
    }
}

void FlushSavedLocked() {
    const std::wstring path = SavedStoreFilePath();
    const std::wstring tmp = path + L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        WriteU32(out, kSavedMagic);
        WriteU32(out, static_cast<uint32_t>(g_saved_map.size()));
        for (const auto& [key, rec] : g_saved_map) {
            WriteStr(out, key);
            WriteU64(out, rec.remote_size);
            WriteU64(out, rec.remote_modified_ft);
            WriteStr(out, rec.local_path);
            WriteU64(out, rec.local_size);
            WriteU64(out, rec.local_write_ft);
        }
        if (!out.good()) return;
    }
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

std::wstring SavedMapKey(const RemoteProfile& prof, const std::wstring& remote_path) {
    return RemotePeerKey(prof) + L"|" + NormalizeRemotePath(remote_path);
}

bool QueryLocalFileMeta(const std::wstring& local_path, uint64_t& out_size, uint64_t& out_write_ft) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(local_path.c_str(), GetFileExInfoStandard, &fad)) return false;
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    out_size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    out_write_ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                   fad.ftLastWriteTime.dwLowDateTime;
    return true;
}

} // namespace

std::wstring RemotePeerKey(const RemoteProfile& prof) {
    if (!prof.device_id.empty()) {
        std::wstring clean;
        clean.reserve(prof.device_id.size());
        for (wchar_t ch : prof.device_id) {
            if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') continue;
            if (ch >= L'A' && ch <= L'Z') clean.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
            else clean.push_back(ch);
        }
        if (!clean.empty()) return L"id:" + clean;
    }
    if (prof.protocol == RemoteProtocol::WebDav) {
        const auto ep = ResolveWebDavEndpoint(prof);
        if (ep.ok) {
            return L"dav:" + LowerAscii(ep.host) + L":" + std::to_wstring(ep.port) + ep.base_path;
        }
        return L"dav:" + LowerAscii(prof.endpoint) + L":" + std::to_wstring(prof.port);
    }
    if (prof.protocol == RemoteProtocol::Smb) {
        return L"smb:" + LowerAscii(prof.endpoint) + L"|" + LowerAscii(prof.remote_root);
    }
    const uint16_t port = (prof.port == 0) ? 22 : prof.port;
    return L"sftp:" + LowerAscii(prof.endpoint) + L":" + std::to_wstring(port);
}

void RegisterSavedRemoteFileSnapshot(const RemoteProfile& prof, const std::wstring& remote_path,
                                     uint64_t remote_size, uint64_t remote_modified_ft,
                                     const std::wstring& local_path,
                                     uint64_t local_size, uint64_t local_write_ft) {
    if (local_path.empty()) return;
    SavedRemoteRecord rec;
    rec.remote_size = (remote_size > 0) ? remote_size : local_size;
    rec.remote_modified_ft = remote_modified_ft;
    rec.local_path = local_path;
    rec.local_size = local_size;
    rec.local_write_ft = local_write_ft;

    std::lock_guard<std::mutex> lock(g_saved_mu);
    EnsureSavedLoadedLocked();
    g_saved_map[SavedMapKey(prof, remote_path)] = std::move(rec);
    FlushSavedLocked();
}

void RegisterSavedRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path,
                             uint64_t remote_size, uint64_t remote_modified_ft,
                             const std::wstring& local_path) {
    if (local_path.empty()) return;
    uint64_t disk_sz = 0, disk_ft = 0;
    if (!QueryLocalFileMeta(local_path, disk_sz, disk_ft)) return;
    RegisterSavedRemoteFileSnapshot(prof, remote_path, remote_size, remote_modified_ft,
                                    local_path, disk_sz, disk_ft);
}

bool ResolveVerifiedSavedRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path,
                                    uint64_t remote_size, uint64_t remote_modified_ft,
                                    std::wstring& out_local_path) {
    out_local_path.clear();
    const std::wstring key = SavedMapKey(prof, remote_path);

    SavedRemoteRecord rec;
    {
        std::lock_guard<std::mutex> lock(g_saved_mu);
        EnsureSavedLoadedLocked();
        auto it = g_saved_map.find(key);
        if (it == g_saved_map.end()) return false;
        rec = it->second;
    }

    // 1. Check remote metadata consistency (size & timestamp if known)
    bool stale = false;
    if (remote_size > 0 && rec.remote_size != remote_size) {
        stale = true;
    }
    if (!stale && remote_modified_ft != 0 && rec.remote_modified_ft != 0) {
        // Allow <= 2s tolerance for FAT/RFC1123/SFTP second-level rounding
        constexpr uint64_t kTol = 20000000ULL;
        const uint64_t diff = (remote_modified_ft > rec.remote_modified_ft)
            ? (remote_modified_ft - rec.remote_modified_ft)
            : (rec.remote_modified_ft - remote_modified_ft);
        if (diff > kTol) stale = true;
    }

    // 2. Verify local file still exists on disk and was not externally edited or truncated
    uint64_t disk_sz = 0, disk_ft = 0;
    if (!stale) {
        if (!QueryLocalFileMeta(rec.local_path, disk_sz, disk_ft) ||
            disk_sz != rec.local_size ||
            disk_ft != rec.local_write_ft) {
            stale = true;
        }
    }

    if (stale) {
        std::lock_guard<std::mutex> lock(g_saved_mu);
        EnsureSavedLoadedLocked();
        auto it = g_saved_map.find(key);
        if (it != g_saved_map.end() && it->second.local_path == rec.local_path &&
            it->second.local_write_ft == rec.local_write_ft) {
            g_saved_map.erase(it);
            FlushSavedLocked();
        }
        return false;
    }

    // Upgrade stored remote_modified_ft if previously 0 and server now reports it
    if (rec.remote_modified_ft == 0 && remote_modified_ft != 0) {
        std::lock_guard<std::mutex> lock(g_saved_mu);
        EnsureSavedLoadedLocked();
        auto it = g_saved_map.find(key);
        if (it != g_saved_map.end()) {
            it->second.remote_modified_ft = remote_modified_ft;
            FlushSavedLocked();
        }
    }

    out_local_path = rec.local_path;
    return true;
}

void RemoveSavedRemoteFile(const RemoteProfile& prof, const std::wstring& remote_path) {
    const std::wstring prefix = SavedMapKey(prof, remote_path);
    const std::wstring dir_prefix = prefix + L"/";

    {
        std::lock_guard<std::mutex> lock(g_saved_mu);
        EnsureSavedLoadedLocked();
        bool removed = false;
        for (auto it = g_saved_map.begin(); it != g_saved_map.end(); ) {
            if (it->first == prefix || it->first.starts_with(dir_prefix)) {
                it = g_saved_map.erase(it);
                removed = true;
            } else {
                ++it;
            }
        }
        if (removed) FlushSavedLocked();
    }
    UnwatchRemoteFile(prof, remote_path);
}

void RenameSavedRemoteFile(const RemoteProfile& prof, const std::wstring& old_remote_path,
                           const std::wstring& new_remote_path) {
    const std::wstring old_key = SavedMapKey(prof, old_remote_path);
    const std::wstring new_key = SavedMapKey(prof, new_remote_path);
    if (old_key == new_key) return;
    const std::wstring old_dir_prefix = old_key + L"/";
    const std::wstring new_dir_prefix = new_key + L"/";

    {
        std::lock_guard<std::mutex> lock(g_saved_mu);
        EnsureSavedLoadedLocked();
        std::vector<std::pair<std::wstring, SavedRemoteRecord>> moved;
        for (auto it = g_saved_map.begin(); it != g_saved_map.end(); ) {
            if (it->first == old_key) {
                moved.emplace_back(new_key, std::move(it->second));
                it = g_saved_map.erase(it);
            } else if (it->first.starts_with(old_dir_prefix)) {
                moved.emplace_back(new_dir_prefix + it->first.substr(old_dir_prefix.size()), std::move(it->second));
                it = g_saved_map.erase(it);
            } else {
                ++it;
            }
        }
        if (!moved.empty()) {
            for (auto& kv : moved) {
                g_saved_map[std::move(kv.first)] = std::move(kv.second);
            }
            FlushSavedLocked();
        }
    }
    NotifyWatchedRemoteFileRenamed(prof, old_remote_path, new_remote_path);
}

void MigrateSavedRemotePeer(const RemoteProfile& old_prof, const RemoteProfile& new_prof) {
    const std::wstring old_pk = RemotePeerKey(old_prof) + L"|";
    const std::wstring new_pk = RemotePeerKey(new_prof) + L"|";
    if (old_pk == new_pk) return;

    {
        std::lock_guard<std::mutex> lock(g_saved_mu);
        EnsureSavedLoadedLocked();
        std::vector<std::pair<std::wstring, SavedRemoteRecord>> migrated;
        for (auto it = g_saved_map.begin(); it != g_saved_map.end(); ) {
            if (it->first.starts_with(old_pk)) {
                migrated.emplace_back(new_pk + it->first.substr(old_pk.size()), std::move(it->second));
                it = g_saved_map.erase(it);
            } else {
                ++it;
            }
        }
        if (!migrated.empty()) {
            for (auto& kv : migrated) {
                g_saved_map[std::move(kv.first)] = std::move(kv.second);
            }
            FlushSavedLocked();
        }
    }
    MigrateWatchedRemoteEditsProfile(old_prof, new_prof);
}

void PruneInvalidSavedRemoteFiles() {
    std::lock_guard<std::mutex> lock(g_saved_mu);
    EnsureSavedLoadedLocked();
    bool changed = false;
    for (auto it = g_saved_map.begin(); it != g_saved_map.end(); ) {
        uint64_t dsz = 0, dft = 0;
        if (!QueryLocalFileMeta(it->second.local_path, dsz, dft) ||
            dsz != it->second.local_size ||
            dft != it->second.local_write_ft) {
            it = g_saved_map.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed) FlushSavedLocked();
}

std::wstring GetRemotePreviewCacheDir() {
    const std::wstring dir = BlinkAppDataDir() + L"\\remote_preview_cache";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

namespace {

void EnsureDirectoryChain(const std::wstring& dir_path) {
    if (dir_path.empty()) return;
    std::wstring norm = dir_path;
    for (wchar_t& ch : norm) {
        if (ch == L'/') ch = L'\\';
    }
    while (norm.size() > 3 && norm.back() == L'\\') norm.pop_back();
    size_t pos = 0;
    if (norm.size() >= 2 && norm[1] == L':') pos = 3;
    else if (norm.starts_with(L"\\\\")) {
        pos = norm.find(L'\\', 2);
        if (pos != std::wstring::npos) pos = norm.find(L'\\', pos + 1);
        if (pos != std::wstring::npos) ++pos;
    }
    while (pos != std::wstring::npos && pos < norm.size()) {
        const size_t next = norm.find(L'\\', pos);
        const std::wstring sub = (next == std::wstring::npos) ? norm : norm.substr(0, next);
        if (!sub.empty()) CreateDirectoryW(sub.c_str(), nullptr);
        if (next == std::wstring::npos) break;
        pos = next + 1;
    }
}

std::wstring SanitizeRealLeafFileName(const std::wstring& file_name, const wchar_t* fallback) {
    std::wstring safe = file_name;
    for (wchar_t& ch : safe) {
        if (ch < 0x20 || ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
            ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            ch = L'_';
        }
    }
    while (!safe.empty() && (safe.back() == L' ' || safe.back() == L'.')) {
        safe.pop_back();
    }
    if (safe.empty() || safe == L"." || safe == L"..") {
        safe = fallback ? fallback : L"remote_file";
    }
    return safe;
}

} // namespace

std::wstring BuildRemoteEditLocalPath(const std::wstring& cache_root_dir,
                                      const RemoteProfile& prof,
                                      const std::wstring& remote_path,
                                      const std::wstring& file_name) {
    std::wstring root = cache_root_dir.empty() ? GetRemotePreviewCacheDir() : cache_root_dir;
    while (root.size() > 3 && (root.back() == L'\\' || root.back() == L'/')) root.pop_back();
    EnsureDirectoryChain(root);

    const std::wstring key = RemotePeerKey(prof) + L"|" + NormalizeRemotePath(remote_path);
    wchar_t hex[24]{};
    swprintf_s(hex, L"%016llx", static_cast<unsigned long long>(Fnv1a64Wide(key)));
    const std::wstring bucket_dir = root + L"\\" + hex;
    CreateDirectoryW(bucket_dir.c_str(), nullptr);

    const std::wstring safe_leaf = SanitizeRealLeafFileName(file_name, L"remote_file");
    return bucket_dir + L"\\" + safe_leaf;
}

std::wstring BuildRemotePreviewCachePath(const RemoteProfile& prof, const std::wstring& remote_path,
                                         const std::wstring& file_name, uint64_t size_bytes, uint64_t modified_ft) {
    const std::wstring key = RemotePeerKey(prof) + L"|" + NormalizeRemotePath(remote_path) + L"|" +
                             std::to_wstring(size_bytes) + L"|" + std::to_wstring(modified_ft);
    wchar_t hex[24]{};
    swprintf_s(hex, L"%016llx_", static_cast<unsigned long long>(Fnv1a64Wide(key)));
    const std::wstring safe_leaf = SanitizeRealLeafFileName(file_name, L"preview.bin");
    return GetRemotePreviewCacheDir() + L"\\" + hex + safe_leaf;
}

void PruneRemotePreviewCache(uint64_t max_bytes) {
    const std::wstring dir = GetRemotePreviewCacheDir();
    if (dir.empty()) return;

    struct DiskItem {
        std::wstring path;
        std::wstring parent_subdir;
        uint64_t size = 0;
        uint64_t last_access_ft = 0;
    };
    std::vector<DiskItem> files;
    uint64_t total = 0;

    auto collect_dir = [&](const std::wstring& scan_dir, const std::wstring& subdir_tag) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((scan_dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring full = scan_dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (subdir_tag.empty()) {
                    WIN32_FIND_DATAW sfd{};
                    HANDLE sh = FindFirstFileW((full + L"\\*").c_str(), &sfd);
                    if (sh != INVALID_HANDLE_VALUE) {
                        do {
                            if (sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                            const std::wstring sfull = full + L"\\" + sfd.cFileName;
                            const uint64_t sz = (static_cast<uint64_t>(sfd.nFileSizeHigh) << 32) | sfd.nFileSizeLow;
                            const uint64_t wft = (static_cast<uint64_t>(sfd.ftLastWriteTime.dwHighDateTime) << 32) |
                                                 sfd.ftLastWriteTime.dwLowDateTime;
                            const uint64_t aft = (static_cast<uint64_t>(sfd.ftLastAccessTime.dwHighDateTime) << 32) |
                                                 sfd.ftLastAccessTime.dwLowDateTime;
                            total += sz;
                            if (!IsActivelyWatchedRemoteEditFile(sfull)) {
                                files.push_back({sfull, full, sz, std::max(wft, aft)});
                            }
                        } while (FindNextFileW(sh, &sfd));
                        FindClose(sh);
                    }
                }
                continue;
            }
            const uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            const uint64_t wft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                 fd.ftLastWriteTime.dwLowDateTime;
            const uint64_t aft = (static_cast<uint64_t>(fd.ftLastAccessTime.dwHighDateTime) << 32) |
                                 fd.ftLastAccessTime.dwLowDateTime;
            total += sz;
            if (!IsActivelyWatchedRemoteEditFile(full)) {
                files.push_back({full, subdir_tag, sz, std::max(wft, aft)});
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    collect_dir(dir, L"");

    if (total <= max_bytes) return;
    std::sort(files.begin(), files.end(), [](const DiskItem& a, const DiskItem& b) {
        return a.last_access_ft < b.last_access_ft;
    });
    const uint64_t target = (max_bytes * 3ULL) / 4ULL;
    for (const auto& f : files) {
        if (total <= target) break;
        if (DeleteFileW(f.path.c_str())) {
            total = (total > f.size) ? (total - f.size) : 0;
            if (!f.parent_subdir.empty()) {
                RemoveDirectoryW(f.parent_subdir.c_str());
            }
        }
    }
}

void ClearRemotePreviewCache() {
    const std::wstring dir = GetRemotePreviewCacheDir();
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::wstring fp = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            WIN32_FIND_DATAW sfd{};
            HANDLE sh = FindFirstFileW((fp + L"\\*").c_str(), &sfd);
            if (sh != INVALID_HANDLE_VALUE) {
                do {
                    if (sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    const std::wstring sfp = fp + L"\\" + sfd.cFileName;
                    if (!IsActivelyWatchedRemoteEditFile(sfp)) {
                        DeleteFileW(sfp.c_str());
                    }
                } while (FindNextFileW(sh, &sfd));
                FindClose(sh);
            }
            RemoveDirectoryW(fp.c_str());
        } else if (!IsActivelyWatchedRemoteEditFile(fp)) {
            DeleteFileW(fp.c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

} // namespace blink::remote
