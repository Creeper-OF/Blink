#include "Blink/FileOps/RecycleBinOps.h"
#include "Blink/Core/FileBrowser.h"

#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace blink::ops {

namespace {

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

std::wstring DisambiguateRestoreTarget(const std::wstring& desired_full_path) {
    if (GetFileAttributesW(desired_full_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return desired_full_path;
    }
    const std::wstring parent = core::ParentDirectoryPath(desired_full_path);
    const size_t slash = desired_full_path.find_last_of(L'\\');
    const std::wstring leaf = (slash != std::wstring::npos) ? desired_full_path.substr(slash + 1) : desired_full_path;
    const DWORD existing_attr = GetFileAttributesW(desired_full_path.c_str());
    const bool is_dir = (existing_attr != INVALID_FILE_ATTRIBUTES && (existing_attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
    const size_t dot = is_dir ? std::wstring::npos : leaf.find_last_of(L'.');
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

OpResult RestoreRecycleBinItems(const std::vector<RecycleBinItem>& items) {
    OpResult res;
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

        const std::wstring dest = DisambiguateRestoreTarget(it.original_path);
        // Clear read-only/system attributes on $R if set before moving back
        const DWORD attrs = GetFileAttributesW(it.data_r_path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_SYSTEM) != 0) {
            SetFileAttributesW(it.data_r_path.c_str(), attrs & ~FILE_ATTRIBUTE_SYSTEM);
        }

        if (MoveFileExW(it.data_r_path.c_str(), dest.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH)) {
            if (!it.meta_i_path.empty()) {
                SetFileAttributesW(it.meta_i_path.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(it.meta_i_path.c_str());
            }
            ++restored;
            last_restored_path = dest;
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
