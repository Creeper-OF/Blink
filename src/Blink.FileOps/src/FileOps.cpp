#include "Blink/FileOps/FileOps.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <unordered_set>
#include <wrl/client.h>

namespace blink::ops {

using Microsoft::WRL::ComPtr;

namespace {

bool IsPathInsideOrEqual(const std::wstring& child_raw, const std::wstring& parent_raw) {
    const std::wstring c = core::ToLowerFast(core::NormalizeDirectoryPath(child_raw));
    const std::wstring p = core::ToLowerFast(core::NormalizeDirectoryPath(parent_raw));
    if (c.empty() || p.empty()) return false;
    if (c == p) return true;
    const std::wstring prefix = (p.back() == L'\\') ? p : (p + L"\\");
    return c.starts_with(prefix);
}

ComPtr<IShellItemArray> MakeShellItemArray(const std::vector<std::wstring>& paths) {
    std::vector<PIDLIST_ABSOLUTE> pidls;
    pidls.reserve(paths.size());
    for (const auto& p : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            pidls.push_back(pidl);
        }
    }
    ComPtr<IShellItemArray> arr;
    if (!pidls.empty()) {
        SHCreateShellItemArrayFromIDLists(
            static_cast<UINT>(pidls.size()),
            const_cast<LPCITEMIDLIST*>(reinterpret_cast<PIDLIST_ABSOLUTE*>(pidls.data())),
            &arr);
    }
    for (auto* pidl : pidls) CoTaskMemFree(pidl);
    return arr;
}

std::wstring UniqueChildPath(const std::wstring& parent, const std::wstring& stem, const std::wstring& ext) {
    std::wstring candidate = core::JoinPath(parent, stem + ext);
    if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
    for (int i = 2; i < 1000; ++i) {
        candidate = core::JoinPath(parent, stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
    }
    return candidate;
}

bool WriteAllToHandle(HANDLE hf, const void* data, size_t len) {
    if (len == 0) return true;
    if (!data) return false;
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t offset = 0;
    while (offset < len) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - offset, 16u * 1024u * 1024u));
        DWORD wr = 0;
        if (!WriteFile(hf, ptr + offset, chunk, &wr, nullptr) || wr != chunk) {
            return false;
        }
        offset += chunk;
    }
    return true;
}

} // namespace

OpResult CopyOrMovePaths(HWND owner, const std::vector<std::wstring>& sources,
                         const std::wstring& dest_dir, bool is_move) {
    OpResult res;
    if (sources.empty() || dest_dir.empty()) {
        res.message = L"缺少源路径或目标目录";
        return res;
    }

    // Real safety guardrail: prevent copying/moving a folder into itself
    for (const auto& s : sources) {
        if (IsPathInsideOrEqual(dest_dir, s)) {
            res.message = L"无法将文件夹复制或移动到它自身内部";
            return res;
        }
    }

    ComPtr<IFileOperation> op;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) {
        res.message = L"初始化 Windows 文件操作引擎失败";
        return res;
    }

    bool same_dir_copy = false;
    if (!is_move) {
        const std::wstring norm_dest = core::ToLowerFast(core::NormalizeDirectoryPath(dest_dir));
        for (const auto& s : sources) {
            const std::wstring norm_parent = core::ToLowerFast(core::NormalizeDirectoryPath(core::ParentDirectoryPath(s)));
            if (!norm_parent.empty() && norm_parent == norm_dest) {
                same_dir_copy = true;
                break;
            }
        }
    }

    DWORD flags = FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR | FOFX_SHOWELEVATIONPROMPT;
    if (same_dir_copy) flags |= FOF_RENAMEONCOLLISION;
    if (!owner) flags |= FOF_SILENT | FOF_NOCONFIRMATION;
    op->SetOperationFlags(flags);
    if (owner) op->SetOwnerWindow(owner);

    auto items = MakeShellItemArray(sources);
    ComPtr<IShellItem> dest_item;
    if (!items || FAILED(SHCreateItemFromParsingName(dest_dir.c_str(), nullptr, IID_PPV_ARGS(&dest_item)))) {
        res.message = L"目标目录不可访问";
        return res;
    }

    HRESULT hr = is_move
        ? op->MoveItems(items.Get(), dest_item.Get())
        : op->CopyItems(items.Get(), dest_item.Get());
    if (SUCCEEDED(hr)) {
        hr = op->PerformOperations();
    }

    BOOL aborted = FALSE;
    op->GetAnyOperationsAborted(&aborted);
    res.ok = SUCCEEDED(hr) && !aborted;
    if (!res.ok) {
        res.win32_error = static_cast<uint32_t>(hr);
        res.message = aborted ? L"操作已取消" : L"文件传输未能全部完成";
    }
    return res;
}

OpResult DeletePathsToRecycleBin(HWND owner, const std::vector<std::wstring>& paths) {
    OpResult res;
    if (paths.empty()) return res;

    ComPtr<IFileOperation> op;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) {
        res.message = L"无法初始化回收站操作";
        return res;
    }

    // FOFX_RECYCLEONDELETE guarantees Recycle Bin only — never silent permanent delete!
    DWORD flags = FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_WANTNUKEWARNING;
    if (!owner) flags |= FOF_SILENT | FOF_NOCONFIRMATION;
    op->SetOperationFlags(flags);
    if (owner) op->SetOwnerWindow(owner);

    auto items = MakeShellItemArray(paths);
    if (!items) {
        res.message = L"待删除项无效";
        return res;
    }

    HRESULT hr = op->DeleteItems(items.Get());
    if (SUCCEEDED(hr)) hr = op->PerformOperations();

    BOOL aborted = FALSE;
    op->GetAnyOperationsAborted(&aborted);
    res.ok = SUCCEEDED(hr) && !aborted;
    if (!res.ok) {
        res.win32_error = static_cast<uint32_t>(hr);
        res.message = aborted ? L"已取消移入回收站" : L"移入回收站失败";
    }
    return res;
}

OpResult DeletePathsPermanently(HWND owner, const std::vector<std::wstring>& paths, bool confirmed) {
    OpResult res;
    if (paths.empty()) return res;
    if (!confirmed) {
        res.message = L"永久删除必须先经过用户确认";
        return res;
    }

    ComPtr<IFileOperation> op;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) {
        res.message = L"无法初始化删除操作";
        return res;
    }

    DWORD flags = FOF_NOCONFIRMATION; // Caller already confirmed explicitly
    if (!owner) flags |= FOF_SILENT;
    op->SetOperationFlags(flags);
    if (owner) op->SetOwnerWindow(owner);

    auto items = MakeShellItemArray(paths);
    if (!items) return res;

    HRESULT hr = op->DeleteItems(items.Get());
    if (SUCCEEDED(hr)) hr = op->PerformOperations();

    BOOL aborted = FALSE;
    op->GetAnyOperationsAborted(&aborted);
    res.ok = SUCCEEDED(hr) && !aborted;
    if (!res.ok) {
        res.win32_error = static_cast<uint32_t>(hr);
        res.message = L"永久删除失败";
    }
    return res;
}

OpResult RenamePath(const std::wstring& old_full_path, const std::wstring& new_name) {
    OpResult res;
    if (old_full_path.empty() || new_name.empty()) {
        res.message = L"文件名不能为空";
        return res;
    }
    if (new_name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos) {
        res.message = L"新名称包含 Windows 不允许的非法字符";
        return res;
    }
    const std::wstring parent = core::ParentDirectoryPath(old_full_path);
    const std::wstring target = core::JoinPath(parent, new_name);
    if (MoveFileExW(old_full_path.c_str(), target.c_str(), 0)) {
        res.ok = true;
        res.created_or_target_path = target;
    } else {
        res.win32_error = GetLastError();
        res.message = L"重命名失败（可能存在同名文件或文件正被占用）";
    }
    return res;
}

OpResult CreateNewFolder(const std::wstring& parent_dir, const std::wstring& base_name) {
    OpResult res;
    if (parent_dir.empty()) return res;
    const std::wstring path = UniqueChildPath(parent_dir, base_name, L"");
    if (CreateDirectoryW(path.c_str(), nullptr)) {
        res.ok = true;
        res.created_or_target_path = path;
    } else {
        res.win32_error = GetLastError();
        res.message = L"新建文件夹失败";
    }
    return res;
}

OpResult CreateNewTextFile(const std::wstring& parent_dir, const std::wstring& base_name) {
    OpResult res;
    if (parent_dir.empty()) return res;
    const size_t dot = base_name.find_last_of(L'.');
    const std::wstring stem = (dot != std::wstring::npos) ? base_name.substr(0, dot) : base_name;
    const std::wstring ext = (dot != std::wstring::npos) ? base_name.substr(dot) : L"";
    const std::wstring path = UniqueChildPath(parent_dir, stem, ext);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        res.ok = true;
        res.created_or_target_path = path;
    } else {
        res.win32_error = GetLastError();
        res.message = L"新建文件失败";
    }
    return res;
}

std::wstring BuildTimestampedClipboardFileName(const std::wstring& prefix,
                                               const std::wstring& ext_with_dot,
                                               const SYSTEMTIME* fixed_local_time) {
    SYSTEMTIME st{};
    if (fixed_local_time) {
        st = *fixed_local_time;
    } else {
        GetLocalTime(&st);
    }
    std::wstring ext = ext_with_dot;
    if (!ext.empty() && ext.front() != L'.') {
        ext.insert(ext.begin(), L'.');
    }
    wchar_t ts[32]{};
    std::swprintf(ts, std::size(ts), L"%04u%02u%02u_%02u%02u%02u",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return (prefix.empty() ? L"剪贴板" : prefix) + L"_" + ts + ext;
}

std::wstring ResolveUniqueChildFileName(const std::wstring& base_file_name,
                                        const std::function<bool(const std::wstring&)>& exists_fn) {
    if (!exists_fn || !exists_fn(base_file_name)) {
        return base_file_name;
    }
    const size_t dot = base_file_name.find_last_of(L'.');
    const std::wstring stem = (dot != std::wstring::npos && dot > 0)
        ? base_file_name.substr(0, dot)
        : base_file_name;
    const std::wstring ext = (dot != std::wstring::npos && dot > 0)
        ? base_file_name.substr(dot)
        : std::wstring{};

    for (int i = 2; i < 10000; ++i) {
        const std::wstring cand = stem + L" (" + std::to_wstring(i) + L")" + ext;
        if (!exists_fn(cand)) return cand;
    }
    return base_file_name;
}

OpResult WriteBinaryFileToDirectory(const std::wstring& parent_dir,
                                    const std::wstring& base_file_name,
                                    const void* data,
                                    size_t len) {
    OpResult res;
    if (parent_dir.empty() || base_file_name.empty()) {
        res.message = L"目标目录或文件名为空";
        return res;
    }
    const std::wstring chosen_name = ResolveUniqueChildFileName(
        base_file_name,
        [&](const std::wstring& cand) {
            return GetFileAttributesW(core::JoinPath(parent_dir, cand).c_str()) != INVALID_FILE_ATTRIBUTES;
        });
    const std::wstring full_path = core::JoinPath(parent_dir, chosen_name);

    HANDLE hf = CreateFileW(full_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        res.win32_error = GetLastError();
        res.message = L"无法在当前目录创建文件（可能无写入权限）";
        return res;
    }
    const bool ok = WriteAllToHandle(hf, data, len);
    const DWORD werr = ok ? 0 : GetLastError();
    CloseHandle(hf);
    if (!ok) {
        DeleteFileW(full_path.c_str());
        res.win32_error = werr;
        res.message = L"写入文件内容失败";
        return res;
    }
    res.ok = true;
    res.created_or_target_path = full_path;
    res.message = L"已保存 " + chosen_name;
    return res;
}

OpResult WriteUtf8TextFileToDirectory(const std::wstring& parent_dir,
                                      const std::wstring& base_file_name,
                                      const std::wstring& wide_text) {
    std::string utf8;
    if (!wide_text.empty()) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wide_text.data(), static_cast<int>(wide_text.size()),
                                          nullptr, 0, nullptr, nullptr);
        if (n > 0) {
            utf8.resize(static_cast<size_t>(n));
            WideCharToMultiByte(CP_UTF8, 0, wide_text.data(), static_cast<int>(wide_text.size()),
                                utf8.data(), n, nullptr, nullptr);
        }
    }
    return WriteBinaryFileToDirectory(parent_dir, base_file_name, utf8.data(), utf8.size());
}

bool SetClipboardFiles(HWND owner, const std::vector<std::wstring>& paths, bool is_cut) {
    if (paths.empty()) return false;

    size_t chars = 1; // Final double-NUL
    for (const auto& p : paths) chars += p.size() + 1;

    const size_t drop_bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL hdrop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, drop_bytes);
    if (!hdrop) return false;

    auto* df = static_cast<DROPFILES*>(GlobalLock(hdrop));
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
    for (const auto& p : paths) {
        std::memcpy(dst, p.data(), p.size() * sizeof(wchar_t));
        dst += p.size();
        *dst++ = L'\0';
    }
    *dst = L'\0';
    GlobalUnlock(hdrop);

    HGLOBAL heff = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (heff) {
        // Match Windows Explorer's Preferred DropEffect mask (COPY|LINK for copy, MOVE for cut).
        *static_cast<DWORD*>(GlobalLock(heff)) = is_cut ? DROPEFFECT_MOVE : (DROPEFFECT_COPY | DROPEFFECT_LINK);
        GlobalUnlock(heff);
    }

    bool opened = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (OpenClipboard(owner)) { opened = true; break; }
        Sleep(12);
    }
    if (!opened) {
        GlobalFree(hdrop);
        if (heff) GlobalFree(heff);
        return false;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_HDROP, hdrop)) {
        GlobalFree(hdrop);
        if (heff) GlobalFree(heff);
        CloseClipboard();
        return false;
    }
    if (heff) {
        const UINT fmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
        if (!fmt || !SetClipboardData(fmt, heff)) GlobalFree(heff);
    }
    CloseClipboard();
    return true;
}

ClipboardPayload ReadClipboardFiles(HWND owner) {
    ClipboardPayload out;
    bool opened = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (OpenClipboard(owner)) { opened = true; break; }
        Sleep(12);
    }
    if (!opened) return out;

    HANDLE hdrop = GetClipboardData(CF_HDROP);
    if (hdrop) {
        // Tolerate trailing non-zero padding from third-party clipboard tools (use DragQueryFileW!)
        const UINT count = DragQueryFileW(static_cast<HDROP>(hdrop), 0xFFFFFFFFu, nullptr, 0);
        out.paths.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            const UINT len = DragQueryFileW(static_cast<HDROP>(hdrop), i, nullptr, 0);
            if (len == 0) continue;
            std::wstring p(len, L'\0');
            DragQueryFileW(static_cast<HDROP>(hdrop), i, p.data(), len + 1);
            out.paths.push_back(std::move(p));
        }
    }

    // Fallback: resolve CFSTR_SHELLIDLIST (e.g. Explorer Libraries / Search Results / virtual folders).
    if (out.paths.empty()) {
        const UINT cida_fmt = RegisterClipboardFormatW(CFSTR_SHELLIDLIST);
        if (cida_fmt) {
            if (HANDLE hcida = GetClipboardData(cida_fmt)) {
                if (const auto* cida = static_cast<const CIDA*>(GlobalLock(hcida))) {
                    const auto* base = reinterpret_cast<const uint8_t*>(cida);
                    const auto* parent_pidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(base + cida->aoffset[0]);
                    for (UINT i = 1; i <= cida->cidl; ++i) {
                        const auto* child_pidl = reinterpret_cast<PCUIDLIST_RELATIVE>(base + cida->aoffset[i]);
                        PIDLIST_ABSOLUTE full = ILCombine(parent_pidl, child_pidl);
                        if (full) {
                            wchar_t path_buf[MAX_PATH]{};
                            if (SHGetPathFromIDListW(full, path_buf) && path_buf[0] != L'\0') {
                                out.paths.emplace_back(path_buf);
                            }
                            ILFree(full);
                        }
                    }
                    GlobalUnlock(hcida);
                }
            }
        }
    }

    const UINT fmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    if (fmt) {
        HANDLE heff = GetClipboardData(fmt);
        if (heff) {
            const auto* eff = static_cast<const DWORD*>(GlobalLock(heff));
            if (eff) {
                // Accept composite masks (e.g. DROPEFFECT_MOVE | DROPEFFECT_LINK)
                out.is_cut = ((*eff) & DROPEFFECT_MOVE) != 0 && ((*eff) & DROPEFFECT_COPY) == 0;
                GlobalUnlock(heff);
            }
        }
    }
    CloseClipboard();
    return out;
}

void UndoManager::Push(UndoRecord rec) {
    undo_.push_back(std::move(rec));
    if (undo_.size() > 64) undo_.erase(undo_.begin());
    redo_.clear();
}

OpResult UndoManager::Undo() {
    OpResult res;
    if (undo_.empty()) {
        res.message = L"没有可撤销的操作";
        return res;
    }
    UndoRecord rec = std::move(undo_.back());
    undo_.pop_back();

    if (rec.kind == UndoKind::Rename || rec.kind == UndoKind::Move) {
        if (MoveFileExW(rec.after_path.c_str(), rec.before_path.c_str(), 0)) {
            res.ok = true;
            redo_.push_back(rec);
        } else {
            res.win32_error = GetLastError();
            res.message = L"撤销移动/重命名失败";
        }
    } else if (rec.kind == UndoKind::NewFolder) {
        if (RemoveDirectoryW(rec.after_path.c_str())) {
            res.ok = true;
            redo_.push_back(std::move(rec));
        } else {
            res.win32_error = GetLastError();
            res.message = L"只能撤销仍为空的新建文件夹";
        }
    } else if (rec.kind == UndoKind::NewFile) {
        rec.saved_bytes.clear();
        const LONGLONG max_snap = rec.allow_large_snapshot ? (32LL * 1024LL * 1024LL) : (1024LL * 1024LL);
        HANDLE hf = CreateFileW(rec.after_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        bool can_snapshot = false;
        if (hf != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(hf, &sz) && sz.QuadPart >= 0 && sz.QuadPart <= max_snap) {
                rec.saved_bytes.resize(static_cast<size_t>(sz.QuadPart));
                DWORD got = 0;
                can_snapshot = (sz.QuadPart == 0) ||
                    (ReadFile(hf, rec.saved_bytes.data(), static_cast<DWORD>(sz.QuadPart), &got, nullptr) &&
                     got == static_cast<DWORD>(sz.QuadPart));
            }
            CloseHandle(hf);
        }
        if (!can_snapshot) {
            res.message = L"新建文件已被写入较大内容，为防数据丢失已跳过撤销删除";
        } else if (DeleteFileW(rec.after_path.c_str())) {
            res.ok = true;
            redo_.push_back(std::move(rec));
        } else {
            res.win32_error = GetLastError();
            res.message = L"撤销新建文件失败";
        }
    }
    return res;
}

OpResult UndoManager::Redo() {
    OpResult res;
    if (redo_.empty()) {
        res.message = L"没有可重做的操作";
        return res;
    }
    UndoRecord rec = std::move(redo_.back());
    redo_.pop_back();

    if (rec.kind == UndoKind::Rename || rec.kind == UndoKind::Move) {
        if (MoveFileExW(rec.before_path.c_str(), rec.after_path.c_str(), 0)) {
            res.ok = true;
            undo_.push_back(rec);
        } else {
            res.win32_error = GetLastError();
            res.message = L"重做失败";
        }
    } else if (rec.kind == UndoKind::NewFolder) {
        if (CreateDirectoryW(rec.after_path.c_str(), nullptr)) {
            res.ok = true;
            undo_.push_back(std::move(rec));
        } else {
            res.win32_error = GetLastError();
            res.message = L"重做新建文件夹失败";
        }
    } else if (rec.kind == UndoKind::NewFile) {
        HANDLE hf = CreateFileW(rec.after_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            const bool wok = WriteAllToHandle(hf, rec.saved_bytes.data(), rec.saved_bytes.size());
            CloseHandle(hf);
            if (wok) {
                res.ok = true;
                undo_.push_back(std::move(rec));
            } else {
                DeleteFileW(rec.after_path.c_str());
                res.message = L"重做新建文件写入失败";
            }
        } else {
            res.win32_error = GetLastError();
            res.message = L"重做新建文件失败";
        }
    }
    return res;
}

} // namespace blink::ops
