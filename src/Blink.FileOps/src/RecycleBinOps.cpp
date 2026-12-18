#include "Blink/FileOps/RecycleBinOps.h"
#include "Blink/Core/FileBrowser.h"

#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace blink::ops {

namespace {

std::atomic<uint64_t> g_recycle_drag_seq{1};

std::wstring CurrentProcessUserSidString() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || !token) {
        return {};
    }
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        CloseHandle(token);
        return {};
    }
    std::vector<uint8_t> buf(needed);
    std::wstring sid_str;
    if (GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
        LPWSTR raw_sid = nullptr;
        if (tu->User.Sid && ConvertSidToStringSidW(tu->User.Sid, &raw_sid) && raw_sid) {
            sid_str = raw_sid;
            LocalFree(raw_sid);
        }
    }
    CloseHandle(token);
    return sid_str;
}

bool EnsureDirectoryRecursive(const std::wstring& dir_path) {
    const std::wstring norm = core::NormalizeDirectoryPath(dir_path);
    if (norm.empty()) return false;
    const DWORD attr = GetFileAttributesW(norm.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true;
    }
    if (norm.size() <= 3 && norm.size() >= 2 && norm[1] == L':') {
        return attr != INVALID_FILE_ATTRIBUTES;
    }
    const std::wstring parent = core::ParentDirectoryPath(norm);
    if (!parent.empty() && parent != norm) {
        EnsureDirectoryRecursive(parent);
    }
    if (CreateDirectoryW(norm.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring SanitizeWinLeafName(std::wstring name, const std::wstring& fallback_path) {
    if (name.empty() && !fallback_path.empty()) {
        const size_t sl = fallback_path.find_last_of(L"\\/");
        name = (sl != std::wstring::npos && sl + 1 < fallback_path.size())
            ? fallback_path.substr(sl + 1)
            : fallback_path;
    }
    for (auto& ch : name) {
        if (ch < 32 || ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
            ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            ch = L'_';
        }
    }
    while (!name.empty() && (name.back() == L' ' || name.back() == L'.')) {
        name.pop_back();
    }
    if (name.empty() || name == L"." || name == L"..") {
        name = L"RestoredItem";
    }
    return name;
}

std::wstring DisambiguateExtractTargetPath(const std::wstring& dest_dir,
                                           const std::wstring& leaf_name,
                                           bool item_is_dir) {
    const std::wstring initial = core::JoinPath(dest_dir, leaf_name);
    if (GetFileAttributesW(initial.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return initial;
    }
    const size_t dot = item_is_dir ? std::wstring::npos : leaf_name.find_last_of(L'.');
    const bool has_ext = (dot != std::wstring::npos && dot > 0);
    const std::wstring stem = has_ext ? leaf_name.substr(0, dot) : leaf_name;
    const std::wstring ext = has_ext ? leaf_name.substr(dot) : L"";
    for (int i = 2; i < 10000; ++i) {
        const std::wstring cand = core::JoinPath(dest_dir, stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return cand;
        }
    }
    return initial;
}

void ClearRecycleSystemAttrs(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN)) != 0) {
        DWORD cleaned = attrs & ~FILE_ATTRIBUTE_SYSTEM;
        SetFileAttributesW(path.c_str(), cleaned == 0 ? FILE_ATTRIBUTE_NORMAL : cleaned);
    }
}

bool DeleteTreeOrFileBestEffort(const std::wstring& path) {
    if (path.empty()) return true;
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return true;

    if ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
            WIN32_FIND_DATAW fd{};
            const std::wstring pat = core::JoinPath(path, L"*");
            HANDLE h = FindFirstFileExW(
                pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (fd.cFileName[0] == L'.' &&
                        (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                        continue;
                    }
                    DeleteTreeOrFileBestEffort(core::JoinPath(path, fd.cFileName));
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        return RemoveDirectoryW(path.c_str()) != FALSE ||
               GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    }

    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    return DeleteFileW(path.c_str()) != FALSE ||
           GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
}

std::wstring DefaultTempRecycleDragRoot() {
    wchar_t temp_buf[MAX_PATH * 2]{};
    const DWORD n = GetTempPathW(static_cast<DWORD>(std::size(temp_buf)), temp_buf);
    std::wstring base = (n > 0) ? std::wstring(temp_buf, n) : L"C:\\Temp\\";
    return core::JoinPath(core::NormalizeDirectoryPath(base), L"BlinkRecycleOut");
}

uint64_t FileTimeToU64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

size_t PruneBlinkDragChildrenInDir(const std::wstring& parent_dir, uint64_t max_age_ms, uint64_t now_100ns) {
    const std::wstring norm = core::NormalizeDirectoryPath(parent_dir);
    if (norm.empty() || GetFileAttributesW(norm.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return 0;
    }
    WIN32_FIND_DATAW fd{};
    const std::wstring pat = core::JoinPath(norm, L".blink_drag_*");
    HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return 0;

    const uint64_t age_100ns = max_age_ms * 10000ULL;
    size_t removed = 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        const uint64_t created_100ns = FileTimeToU64(fd.ftCreationTime);
        const bool expired = (max_age_ms == 0) ||
                             (now_100ns >= created_100ns && (now_100ns - created_100ns) >= age_100ns);
        if (!expired) continue;
        if (DeleteTreeOrFileBestEffort(core::JoinPath(norm, fd.cFileName))) {
            ++removed;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return removed;
}

uint64_t ComputeDirectorySizeQuick(const std::wstring& dir_path, int depth = 0) {
    if (depth > 8) return 0;
    uint64_t total = 0;
    WIN32_FIND_DATAW fd{};
    const std::wstring pat = core::JoinPath(dir_path, L"*");
    HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int count = 0;
    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
                total += ComputeDirectorySizeQuick(core::JoinPath(dir_path, fd.cFileName), depth + 1);
            }
        } else {
            total += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        }
        if (++count > 4000) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return total;
}

} // namespace

std::wstring DisambiguateRestoreTargetPath(const std::wstring& desired_full_path, bool item_is_dir) {
    if (GetFileAttributesW(desired_full_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return desired_full_path;
    }
    const std::wstring parent = core::ParentDirectoryPath(desired_full_path);
    const size_t slash = desired_full_path.find_last_of(L'\\');
    const std::wstring leaf = (slash != std::wstring::npos) ? desired_full_path.substr(slash + 1) : desired_full_path;
    const size_t dot = item_is_dir ? std::wstring::npos : leaf.find_last_of(L'.');
    const bool has_ext = (dot != std::wstring::npos && dot > 0);
    const std::wstring stem = has_ext ? leaf.substr(0, dot) : leaf;
    const std::wstring ext = has_ext ? leaf.substr(dot) : L"";

    for (int i = 1; i < 10000; ++i) {
        const std::wstring suffix = (i == 1)
            ? L" (还原)"
            : (L" (还原 " + std::to_wstring(i) + L")");
        const std::wstring candidate = core::JoinPath(parent, stem + suffix + ext);
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return candidate;
        }
    }
    return desired_full_path;
}

bool CopyPathRecursiveClean(const std::wstring& src_path,
                            const std::wstring& dst_path,
                            bool is_directory) {
    if (src_path.empty() || dst_path.empty()) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(src_path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    const bool actual_dir = ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) || is_directory;
    if (!actual_dir || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        const std::wstring parent = core::ParentDirectoryPath(dst_path);
        if (!parent.empty() && !EnsureDirectoryRecursive(parent)) return false;
        if (!CopyFileW(src_path.c_str(), dst_path.c_str(), FALSE)) return false;
        ClearRecycleSystemAttrs(dst_path);
        return true;
    }

    if (!EnsureDirectoryRecursive(dst_path)) return false;
    ClearRecycleSystemAttrs(dst_path);

    WIN32_FIND_DATAW fd{};
    const std::wstring pat = core::JoinPath(src_path, L"*");
    HANDLE h = FindFirstFileExW(
        pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        return true;
    }
    bool all_ok = true;
    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        const std::wstring child_src = core::JoinPath(src_path, fd.cFileName);
        const std::wstring child_dst = core::JoinPath(dst_path, fd.cFileName);
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                if (!EnsureDirectoryRecursive(child_dst)) {
                    all_ok = false;
                    break;
                }
            } else if (!CopyPathRecursiveClean(child_src, child_dst, true)) {
                all_ok = false;
                break;
            }
        } else {
            if (!CopyPathRecursiveClean(child_src, child_dst, false)) {
                all_ok = false;
                break;
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return all_ok;
}

bool MovePathWithCrossVolumeFallback(const std::wstring& src_path,
                                     const std::wstring& dst_path,
                                     bool is_directory) {
    if (src_path.empty() || dst_path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(src_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    const bool actual_dir = ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) || is_directory;
    if ((attrs & FILE_ATTRIBUTE_SYSTEM) != 0) {
        const DWORD cleaned = attrs & ~FILE_ATTRIBUTE_SYSTEM;
        SetFileAttributesW(src_path.c_str(), cleaned == 0 ? FILE_ATTRIBUTE_NORMAL : cleaned);
    }
    const std::wstring parent = core::ParentDirectoryPath(dst_path);
    if (!parent.empty() && !EnsureDirectoryRecursive(parent)) {
        return false;
    }

    const DWORD move_flags = actual_dir
        ? MOVEFILE_WRITE_THROUGH
        : (MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH);
    if (MoveFileExW(src_path.c_str(), dst_path.c_str(), move_flags)) {
        return true;
    }

    const DWORD err = GetLastError();
    if (actual_dir || err == ERROR_NOT_SAME_DEVICE) {
        if (CopyPathRecursiveClean(src_path, dst_path, actual_dir)) {
            DeleteTreeOrFileBestEffort(src_path);
            return true;
        }
        SetLastError(err);
    }
    return false;
}

bool ParseRecycleBinMetaBytes(const uint8_t* data,
                              size_t len,
                              uint64_t& out_size,
                              uint64_t& out_deleted_ft,
                              std::wstring& out_original_path) {
    out_size = 0;
    out_deleted_ft = 0;
    out_original_path.clear();
    if (!data || len < 28) return false;

    uint64_t version = 0;
    uint64_t fsize = 0;
    uint64_t del_ft = 0;
    std::memcpy(&version, data, 8);
    std::memcpy(&fsize, data + 8, 8);
    std::memcpy(&del_ft, data + 16, 8);

    std::wstring raw_path;
    if (version == 2) {
        uint32_t char_count = 0;
        std::memcpy(&char_count, data + 24, 4);
        if (char_count == 0 || char_count > 32768) return false;
        const size_t avail_bytes = len - 28;
        const size_t max_chars = std::min<size_t>(char_count, avail_bytes / sizeof(wchar_t));
        if (max_chars == 0) return false;
        raw_path.resize(max_chars);
        std::memcpy(raw_path.data(), data + 28, max_chars * sizeof(wchar_t));
    } else if (version == 1) {
        if (len < 24 + sizeof(wchar_t) * 2) return false;
        const size_t max_chars = std::min<size_t>(260, (len - 24) / sizeof(wchar_t));
        raw_path.resize(max_chars);
        std::memcpy(raw_path.data(), data + 24, max_chars * sizeof(wchar_t));
    } else {
        return false;
    }

    const size_t nul = raw_path.find(L'\0');
    if (nul != std::wstring::npos) raw_path.resize(nul);
    if (raw_path.starts_with(L"\\\\?\\UNC\\")) {
        raw_path = L"\\\\" + raw_path.substr(8);
    } else if (raw_path.starts_with(L"\\\\?\\")) {
        raw_path.erase(0, 4);
    }
    raw_path = core::NormalizeDirectoryPath(raw_path);
    if (raw_path.empty()) return false;

    out_size = fsize;
    out_deleted_ft = del_ft;
    out_original_path = std::move(raw_path);
    return true;
}

std::vector<RecycleBinItem> ScanRecycleBinSidFolder(const std::wstring& sid_dir) {
    std::vector<RecycleBinItem> items;
    const std::wstring norm_sid = core::NormalizeDirectoryPath(sid_dir);
    if (norm_sid.empty()) return items;

    WIN32_FIND_DATAW fd{};
    const std::wstring pattern = core::JoinPath(norm_sid, L"$I*");
    HANDLE h = FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return items;

    uint8_t buf[8192];
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const std::wstring i_name = fd.cFileName;
        if (i_name.size() < 3 || i_name[0] != L'$' || (i_name[1] != L'I' && i_name[1] != L'i')) continue;

        std::wstring r_name = i_name;
        r_name[1] = L'R';
        const std::wstring i_full = core::JoinPath(norm_sid, i_name);
        const std::wstring r_full = core::JoinPath(norm_sid, r_name);

        WIN32_FILE_ATTRIBUTE_DATA r_fad{};
        if (!GetFileAttributesExW(r_full.c_str(), GetFileExInfoStandard, &r_fad)) {
            continue; // Orphaned $I file without payload
        }

        HANDLE hf = CreateFileW(i_full.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) continue;
        DWORD got = 0;
        const BOOL rd_ok = ReadFile(hf, buf, sizeof(buf), &got, nullptr);
        CloseHandle(hf);
        if (!rd_ok || got < 28) continue;

        uint64_t meta_size = 0;
        uint64_t del_ft = 0;
        std::wstring orig_path;
        if (!ParseRecycleBinMetaBytes(buf, got, meta_size, del_ft, orig_path)) continue;

        RecycleBinItem it;
        it.original_path = std::move(orig_path);
        it.original_parent = core::ParentDirectoryPath(it.original_path);
        const size_t sl = it.original_path.find_last_of(L'\\');
        it.display_name = (sl != std::wstring::npos && sl + 1 < it.original_path.size())
            ? it.original_path.substr(sl + 1)
            : it.original_path;
        it.meta_i_path = i_full;
        it.data_r_path = r_full;
        it.is_directory = (r_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const uint64_t disk_sz = (static_cast<uint64_t>(r_fad.nFileSizeHigh) << 32) | r_fad.nFileSizeLow;
        if (meta_size > 0) {
            it.size_bytes = meta_size;
        } else if (!it.is_directory) {
            it.size_bytes = disk_sz;
        } else {
            it.size_bytes = ComputeDirectorySizeQuick(r_full);
        }
        if (del_ft == 0) {
            del_ft = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        }
        it.deleted_ft = del_ft;
        items.push_back(std::move(it));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    std::sort(items.begin(), items.end(), [](const RecycleBinItem& a, const RecycleBinItem& b) {
        if (a.deleted_ft != b.deleted_ft) return a.deleted_ft > b.deleted_ft;
        return a.display_name < b.display_name;
    });
    return items;
}

std::vector<RecycleBinItem> EnumerateSystemRecycleBin() {
    std::vector<RecycleBinItem> all;
    const std::wstring sid = CurrentProcessUserSidString();
    const DWORD mask = GetLogicalDrives();

    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        const UINT dtype = GetDriveTypeW(root);
        if (dtype != DRIVE_FIXED && dtype != DRIVE_REMOVABLE) continue;
        if (core::IsPotentiallySlowOrVirtualPath(root)) continue;

        const std::wstring rb_root = std::wstring(root) + L"$Recycle.Bin";
        if (GetFileAttributesW(rb_root.c_str()) == INVALID_FILE_ATTRIBUTES) continue;

        std::unordered_set<std::wstring> scanned_lower;
        if (!sid.empty()) {
            const std::wstring sid_dir = core::JoinPath(rb_root, sid);
            if (GetFileAttributesW(sid_dir.c_str()) != INVALID_FILE_ATTRIBUTES) {
                scanned_lower.insert(core::ToLowerFast(sid_dir));
                auto sub = ScanRecycleBinSidFolder(sid_dir);
                for (auto& it : sub) all.push_back(std::move(it));
            }
        }

        // Also check any accessible SID folder (e.g. external NTFS drives where current user has access)
        WIN32_FIND_DATAW sfd{};
        const std::wstring pat = core::JoinPath(rb_root, L"S-1-5-*");
        HANDLE hs = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &sfd, FindExSearchNameMatch, nullptr, 0);
        if (hs != INVALID_HANDLE_VALUE) {
            do {
                if ((sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
                const std::wstring sub_dir = core::JoinPath(rb_root, sfd.cFileName);
                if (!scanned_lower.insert(core::ToLowerFast(sub_dir)).second) continue;
                auto sub = ScanRecycleBinSidFolder(sub_dir);
                for (auto& it : sub) all.push_back(std::move(it));
            } while (FindNextFileW(hs, &sfd));
            FindClose(hs);
        }
    }

    std::sort(all.begin(), all.end(), [](const RecycleBinItem& a, const RecycleBinItem& b) {
        if (a.deleted_ft != b.deleted_ft) return a.deleted_ft > b.deleted_ft;
        return a.display_name < b.display_name;
    });
    return all;
}

OpResult RestoreRecycleBinItems(const std::vector<RecycleBinItem>& items,
                                std::vector<std::wstring>* out_restored_paths) {
    OpResult res;
    if (out_restored_paths) out_restored_paths->clear();
    if (items.empty()) {
        res.message = L"没有可还原的回收站项目";
        return res;
    }

    size_t restored = 0;
    std::wstring last_restored_path;
    DWORD last_err = 0;
    std::unordered_set<std::wstring> notified_dirs;

    for (const auto& it : items) {
        if (it.data_r_path.empty() || it.original_path.empty()) continue;
        const std::wstring parent = core::ParentDirectoryPath(it.original_path);
        if (!parent.empty() && !EnsureDirectoryRecursive(parent)) {
            last_err = GetLastError();
            continue;
        }

        const std::wstring dest = DisambiguateRestoreTargetPath(it.original_path, it.is_directory);
        if (MovePathWithCrossVolumeFallback(it.data_r_path, dest, it.is_directory)) {
            if (!it.meta_i_path.empty()) {
                SetFileAttributesW(it.meta_i_path.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(it.meta_i_path.c_str());
            }
            ++restored;
            last_restored_path = dest;
            if (out_restored_paths) out_restored_paths->push_back(dest);
            if (!parent.empty()) notified_dirs.insert(parent);
        } else {
            last_err = GetLastError();
        }
    }

    for (const auto& d : notified_dirs) {
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, d.c_str(), nullptr);
    }
    SHChangeNotify(SHCNE_UPDATEIMAGE, SHCNF_DWORD, nullptr, nullptr);

    if (restored > 0) {
        res.ok = true;
        res.created_or_target_path = last_restored_path;
        res.message = (restored == items.size())
            ? (L"已还原 " + std::to_wstring(restored) + L" 项到原位置")
            : (L"已还原 " + std::to_wstring(restored) + L" / " + std::to_wstring(items.size()) + L" 项");
    } else {
        res.win32_error = last_err;
        res.message = L"还原失败（原磁盘可能不存在或权限不足）";
    }
    return res;
}

OpResult ExtractRecycleBinItemsToDirectory(const std::vector<RecycleBinItem>& items,
                                           const std::wstring& dest_dir,
                                           bool consume_from_recycle_bin,
                                           std::vector<std::wstring>* out_created_paths) {
    OpResult res;
    if (out_created_paths) out_created_paths->clear();
    const std::wstring norm_dest = core::NormalizeDirectoryPath(dest_dir);
    if (items.empty() || norm_dest.empty()) {
        res.message = L"没有可提取的回收站项目或目标目录无效";
        return res;
    }
    if (!EnsureDirectoryRecursive(norm_dest)) {
        res.win32_error = GetLastError();
        res.message = L"无法访问或创建目标目录";
        return res;
    }

    size_t succeeded = 0;
    std::wstring last_target;
    DWORD last_err = 0;

    for (const auto& it : items) {
        if (it.data_r_path.empty()) continue;
        const DWORD r_attr = GetFileAttributesW(it.data_r_path.c_str());
        if (r_attr == INVALID_FILE_ATTRIBUTES) {
            last_err = ERROR_FILE_NOT_FOUND;
            continue;
        }
        const bool is_dir = ((r_attr & FILE_ATTRIBUTE_DIRECTORY) != 0) || it.is_directory;
        const std::wstring leaf = SanitizeWinLeafName(it.display_name, it.original_path);
        const std::wstring target = DisambiguateExtractTargetPath(norm_dest, leaf, is_dir);

        bool item_ok = false;
        if (consume_from_recycle_bin) {
            item_ok = MovePathWithCrossVolumeFallback(it.data_r_path, target, is_dir);
            if (item_ok && !it.meta_i_path.empty()) {
                SetFileAttributesW(it.meta_i_path.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(it.meta_i_path.c_str());
            }
        } else {
            item_ok = CopyPathRecursiveClean(it.data_r_path, target, is_dir);
        }

        if (item_ok) {
            ++succeeded;
            last_target = target;
            if (out_created_paths) out_created_paths->push_back(target);
        } else {
            last_err = GetLastError();
        }
    }

    if (succeeded > 0) {
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, norm_dest.c_str(), nullptr);
        if (consume_from_recycle_bin) {
            SHChangeNotify(SHCNE_UPDATEIMAGE, SHCNF_DWORD, nullptr, nullptr);
        }
        res.ok = true;
        res.created_or_target_path = last_target;
        res.message = (consume_from_recycle_bin ? L"已从回收站还原 " : L"已从回收站复制 ") +
                      std::to_wstring(succeeded) + L" 项到目标目录";
    } else {
        res.win32_error = last_err;
        res.message = L"从回收站提取文件失败";
    }
    return res;
}

bool PrepareRecycleBinDragSession(const std::vector<RecycleBinItem>& items,
                                  RecycleDragSession& out_session,
                                  const std::wstring& custom_staging_root) {
    out_session = {};
    if (items.empty()) return false;

    const uint64_t seq = g_recycle_drag_seq.fetch_add(1, std::memory_order_relaxed);
    const std::wstring sess_leaf = L".blink_drag_" + std::to_wstring(GetTickCount64()) +
                                   L"_" + std::to_wstring(seq);

    std::unordered_map<std::wstring, std::wstring> root_to_session_dir;
    auto ensure_session_dir_for = [&](const std::wstring& data_r_path) -> std::wstring {
        std::wstring preferred_base = custom_staging_root.empty()
            ? core::ParentDirectoryPath(data_r_path)
            : core::NormalizeDirectoryPath(custom_staging_root);
        if (preferred_base.empty()) {
            preferred_base = DefaultTempRecycleDragRoot();
        }
        const std::wstring key_low = core::ToLowerFast(preferred_base);
        auto found = root_to_session_dir.find(key_low);
        if (found != root_to_session_dir.end()) {
            return found->second;
        }

        std::wstring cand = core::JoinPath(preferred_base, sess_leaf);
        if (!EnsureDirectoryRecursive(cand)) {
            const std::wstring fb_base = DefaultTempRecycleDragRoot();
            cand = core::JoinPath(fb_base, sess_leaf);
            if (!EnsureDirectoryRecursive(cand)) {
                return {};
            }
        }
        SetFileAttributesW(cand.c_str(), FILE_ATTRIBUTE_HIDDEN);
        root_to_session_dir.emplace(key_low, cand);
        out_session.session_dirs.push_back(cand);
        return cand;
    };

    out_session.entries.reserve(items.size());
    out_session.staged_paths.reserve(items.size());

    for (size_t idx = 0; idx < items.size(); ++idx) {
        const auto& it = items[idx];
        if (it.data_r_path.empty()) continue;
        const DWORD r_attr = GetFileAttributesW(it.data_r_path.c_str());
        if (r_attr == INVALID_FILE_ATTRIBUTES) continue;

        const std::wstring sess_dir = ensure_session_dir_for(it.data_r_path);
        if (sess_dir.empty()) continue;

        const std::wstring slot_dir = core::JoinPath(sess_dir, std::to_wstring(idx));
        if (!EnsureDirectoryRecursive(slot_dir)) continue;

        const bool is_dir = ((r_attr & FILE_ATTRIBUTE_DIRECTORY) != 0) || it.is_directory;
        const std::wstring safe_leaf = SanitizeWinLeafName(it.display_name, it.original_path);
        const std::wstring staged = core::JoinPath(slot_dir, safe_leaf);

        if ((r_attr & FILE_ATTRIBUTE_SYSTEM) != 0) {
            const DWORD cleaned = r_attr & ~FILE_ATTRIBUTE_SYSTEM;
            SetFileAttributesW(it.data_r_path.c_str(), cleaned == 0 ? FILE_ATTRIBUTE_NORMAL : cleaned);
        }

        RecycleDragEntry entry;
        entry.item = it;
        entry.item.is_directory = is_dir;
        entry.slot_dir = slot_dir;
        entry.staged_path = staged;

        bool staged_ok = false;
        if (!is_dir) {
            if (CreateHardLinkW(staged.c_str(), it.data_r_path.c_str(), nullptr)) {
                entry.hardlinked = true;
                staged_ok = true;
            } else if (MoveFileExW(it.data_r_path.c_str(), staged.c_str(), 0)) {
                entry.moved_from_r = true;
                staged_ok = true;
            } else if (CopyPathRecursiveClean(it.data_r_path, staged, false)) {
                entry.copied_from_r = true;
                staged_ok = true;
            }
        } else {
            if (MoveFileExW(it.data_r_path.c_str(), staged.c_str(), 0)) {
                entry.moved_from_r = true;
                staged_ok = true;
            } else if (CopyPathRecursiveClean(it.data_r_path, staged, true)) {
                entry.copied_from_r = true;
                staged_ok = true;
            }
        }

        if (staged_ok) {
            out_session.staged_paths.push_back(staged);
            out_session.entries.push_back(std::move(entry));
        } else {
            RemoveDirectoryW(slot_dir.c_str());
        }
    }

    if (out_session.staged_paths.empty()) {
        for (const auto& sdir : out_session.session_dirs) {
            DeleteTreeOrFileBestEffort(sdir);
        }
        out_session = {};
        return false;
    }
    return true;
}

RecycleDragDisposition ClassifyRecycleDragDisposition(HRESULT hr_drag,
                                                      DWORD drop_effect,
                                                      bool has_performed_effect,
                                                      DWORD performed_effect,
                                                      bool has_logical_effect,
                                                      DWORD logical_effect,
                                                      const RecycleDragSession& session) {
    bool any_staged_moved_away = false;
    for (const auto& e : session.entries) {
        if (!e.staged_path.empty() &&
            GetFileAttributesW(e.staged_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            any_staged_moved_away = true;
            break;
        }
    }
    if (any_staged_moved_away) {
        return RecycleDragDisposition::MovedUnoptimized;
    }
    if (hr_drag == DRAGDROP_S_CANCEL) {
        return RecycleDragDisposition::Cancelled;
    }

    const bool unopt_move =
        (has_performed_effect && (performed_effect & DROPEFFECT_MOVE) != 0) ||
        (!has_performed_effect && (drop_effect & DROPEFFECT_MOVE) != 0);
    if (unopt_move) {
        return RecycleDragDisposition::MovedUnoptimized;
    }

    if (has_logical_effect && (logical_effect & DROPEFFECT_MOVE) != 0) {
        return RecycleDragDisposition::MovedOptimizedAsync;
    }

    const bool is_copy =
        (has_logical_effect && (logical_effect & DROPEFFECT_COPY) != 0) ||
        (has_performed_effect && (performed_effect & DROPEFFECT_COPY) != 0) ||
        ((drop_effect & DROPEFFECT_COPY) != 0);
    if (is_copy) {
        return RecycleDragDisposition::Copied;
    }

    return RecycleDragDisposition::Cancelled;
}

void FinalizeRecycleBinDragSession(RecycleDragSession& session,
                                   RecycleDragDisposition disposition) {
    bool purged_any = false;
    for (const auto& e : session.entries) {
        const bool staged_exists =
            !e.staged_path.empty() &&
            (GetFileAttributesW(e.staged_path.c_str()) != INVALID_FILE_ATTRIBUTES);

        switch (disposition) {
            case RecycleDragDisposition::MovedUnoptimized: {
                if (staged_exists) {
                    DeleteTreeOrFileBestEffort(e.staged_path);
                }
                if (!e.item.data_r_path.empty() &&
                    GetFileAttributesW(e.item.data_r_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    DeleteTreeOrFileBestEffort(e.item.data_r_path);
                }
                if (!e.item.meta_i_path.empty()) {
                    SetFileAttributesW(e.item.meta_i_path.c_str(), FILE_ATTRIBUTE_NORMAL);
                    DeleteFileW(e.item.meta_i_path.c_str());
                }
                if (!e.slot_dir.empty()) {
                    SetFileAttributesW(e.slot_dir.c_str(), FILE_ATTRIBUTE_NORMAL);
                    RemoveDirectoryW(e.slot_dir.c_str());
                }
                purged_any = true;
                break;
            }
            case RecycleDragDisposition::MovedOptimizedAsync: {
                // Explorer's async IFileOperation worker thread is moving `e.staged_path` directly.
                // Unlink $R (for hardlinked/copied files) and $I immediately so the item leaves
                // the Recycle Bin right away, while keeping `e.staged_path` untouched for Explorer!
                if (!e.moved_from_r && !e.item.data_r_path.empty() &&
                    GetFileAttributesW(e.item.data_r_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    DeleteTreeOrFileBestEffort(e.item.data_r_path);
                }
                if (!e.item.meta_i_path.empty()) {
                    SetFileAttributesW(e.item.meta_i_path.c_str(), FILE_ATTRIBUTE_NORMAL);
                    DeleteFileW(e.item.meta_i_path.c_str());
                }
                if (!staged_exists && !e.slot_dir.empty()) {
                    SetFileAttributesW(e.slot_dir.c_str(), FILE_ATTRIBUTE_NORMAL);
                    RemoveDirectoryW(e.slot_dir.c_str());
                }
                purged_any = true;
                break;
            }
            case RecycleDragDisposition::Copied: {
                // Keep $R + $I intact in Recycle Bin AND keep `e.staged_path` alive for async web/IM uploaders.
                if (e.moved_from_r && staged_exists &&
                    !e.item.data_r_path.empty() &&
                    GetFileAttributesW(e.item.data_r_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                    CopyPathRecursiveClean(e.staged_path, e.item.data_r_path, e.item.is_directory);
                }
                break;
            }
            case RecycleDragDisposition::Cancelled:
            default: {
                if (staged_exists) {
                    if (e.moved_from_r && !e.item.data_r_path.empty() &&
                        GetFileAttributesW(e.item.data_r_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                        if (!MoveFileExW(e.staged_path.c_str(), e.item.data_r_path.c_str(), 0)) {
                            MovePathWithCrossVolumeFallback(e.staged_path, e.item.data_r_path, e.item.is_directory);
                        }
                    } else {
                        DeleteTreeOrFileBestEffort(e.staged_path);
                    }
                }
                if (!e.slot_dir.empty()) {
                    SetFileAttributesW(e.slot_dir.c_str(), FILE_ATTRIBUTE_NORMAL);
                    RemoveDirectoryW(e.slot_dir.c_str());
                }
                break;
            }
        }
    }

    if (disposition == RecycleDragDisposition::Cancelled ||
        disposition == RecycleDragDisposition::MovedUnoptimized) {
        for (const auto& sdir : session.session_dirs) {
            SetFileAttributesW(sdir.c_str(), FILE_ATTRIBUTE_NORMAL);
            RemoveDirectoryW(sdir.c_str());
        }
    }
    if (purged_any) {
        SHChangeNotify(SHCNE_UPDATEIMAGE, SHCNF_DWORD, nullptr, nullptr);
    }
    session = {};
}

size_t PruneStaleRecycleDragDirs(uint64_t max_age_ms, const std::wstring& custom_staging_root) {
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    const uint64_t now_100ns = FileTimeToU64(now_ft);

    if (!custom_staging_root.empty()) {
        return PruneBlinkDragChildrenInDir(custom_staging_root, max_age_ms, now_100ns);
    }

    size_t total_removed = PruneBlinkDragChildrenInDir(DefaultTempRecycleDragRoot(), max_age_ms, now_100ns);
    const std::wstring sid = CurrentProcessUserSidString();
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        const UINT dtype = GetDriveTypeW(root);
        if (dtype != DRIVE_FIXED && dtype != DRIVE_REMOVABLE) continue;
        if (core::IsPotentiallySlowOrVirtualPath(root)) continue;

        const std::wstring rb_root = std::wstring(root) + L"$Recycle.Bin";
        if (GetFileAttributesW(rb_root.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        if (!sid.empty()) {
            total_removed += PruneBlinkDragChildrenInDir(core::JoinPath(rb_root, sid), max_age_ms, now_100ns);
        }
    }
    return total_removed;
}

OpResult PurgeRecycleBinItems(const std::vector<RecycleBinItem>& items) {
    OpResult res;
    if (items.empty()) {
        res.message = L"没有选中的回收站项目";
        return res;
    }

    std::vector<std::wstring> r_paths;
    r_paths.reserve(items.size());
    for (const auto& it : items) {
        if (!it.data_r_path.empty() && GetFileAttributesW(it.data_r_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            SetFileAttributesW(it.data_r_path.c_str(), FILE_ATTRIBUTE_NORMAL);
            r_paths.push_back(it.data_r_path);
        }
    }

    bool ok_payload = true;
    if (!r_paths.empty()) {
        const auto del_res = DeletePathsPermanently(nullptr, r_paths, true);
        ok_payload = del_res.ok;
        if (!del_res.ok) res.win32_error = del_res.win32_error;
    }

    size_t cleaned = 0;
    for (const auto& it : items) {
        if (!it.meta_i_path.empty()) {
            SetFileAttributesW(it.meta_i_path.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (DeleteFileW(it.meta_i_path.c_str()) || GetFileAttributesW(it.meta_i_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                ++cleaned;
            }
        }
    }
    SHChangeNotify(SHCNE_UPDATEIMAGE, SHCNF_DWORD, nullptr, nullptr);

    res.ok = ok_payload && (cleaned > 0 || r_paths.empty());
    res.message = res.ok
        ? (L"已从回收站彻底删除 " + std::to_wstring(items.size()) + L" 项")
        : L"彻底删除部分回收站项目失败";
    return res;
}

OpResult EmptySystemRecycleBin(HWND owner) {
    OpResult res;
    const HRESULT hr = SHEmptyRecycleBinW(
        owner, nullptr, SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
    // SHEmptyRecycleBinW returns E_UNEXPECTED (0x8000FFFF) on Windows when the Recycle Bin is already empty!
    if (SUCCEEDED(hr) || hr == E_UNEXPECTED || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
        res.ok = true;
        res.message = L"已清空回收站";
        SHChangeNotify(SHCNE_UPDATEIMAGE, SHCNF_DWORD, nullptr, nullptr);
    } else {
        res.win32_error = static_cast<uint32_t>(hr);
        res.message = L"清空回收站失败";
    }
    return res;
}

} // namespace blink::ops
