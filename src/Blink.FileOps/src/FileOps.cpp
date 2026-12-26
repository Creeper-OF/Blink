#include "Blink/FileOps/FileOps.h"
#include "Blink/FileOps/RecycleBinOps.h"
#include "Blink/Core/FileBrowser.h"

#include <algorithm>
#include <atomic>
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

std::wstring DeriveMetaIPathFromDataR(const std::wstring& data_r_path) {
    if (data_r_path.empty()) return {};
    const size_t sl = data_r_path.find_last_of(L"\\/");
    const size_t leaf_pos = (sl == std::wstring::npos) ? 0 : (sl + 1);
    if (leaf_pos + 2 < data_r_path.size() &&
        data_r_path[leaf_pos] == L'$' &&
        (data_r_path[leaf_pos + 1] == L'R' || data_r_path[leaf_pos + 1] == L'r')) {
        std::wstring meta = data_r_path;
        meta[leaf_pos + 1] = L'I';
        return meta;
    }
    return {};
}

class RecycleDeleteProgressSink final : public IFileOperationProgressSink {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IFileOperationProgressSink) {
            *ppv = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD,
                                             IShellItem* psiItem,
                                             HRESULT hrDelete,
                                             IShellItem* psiNewlyCreated) override {
        if (FAILED(hrDelete) || !psiItem || !psiNewlyCreated) return S_OK;
        PWSTR orig_raw = nullptr;
        PWSTR new_raw = nullptr;
        std::wstring orig_p;
        std::wstring new_r;
        if (SUCCEEDED(psiItem->GetDisplayName(SIGDN_FILESYSPATH, &orig_raw)) && orig_raw) {
            orig_p = core::ExpandLocalShortPath(core::NormalizeDirectoryPath(orig_raw));
            CoTaskMemFree(orig_raw);
        }
        if (SUCCEEDED(psiNewlyCreated->GetDisplayName(SIGDN_FILESYSPATH, &new_raw)) && new_raw) {
            new_r = core::NormalizeDirectoryPath(new_raw);
            CoTaskMemFree(new_raw);
        }
        if (!orig_p.empty() && !new_r.empty()) {
            RecycledItemRecord rec;
            rec.original_path = std::move(orig_p);
            rec.data_r_path = std::move(new_r);
            rec.meta_i_path = DeriveMetaIPathFromDataR(rec.data_r_path);
            const DWORD attr = GetFileAttributesW(rec.data_r_path.c_str());
            rec.is_directory = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
            captured.push_back(std::move(rec));
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }

    std::vector<RecycledItemRecord> captured;

private:
    std::atomic<ULONG> refs_{1};
};

RecycleBinItem BuildRecycleItemFromRecord(const RecycledItemRecord& rec) {
    RecycleBinItem it;
    it.original_path = rec.original_path;
    it.original_parent = core::ParentDirectoryPath(rec.original_path);
    const size_t sl = rec.original_path.find_last_of(L'\\');
    it.display_name = (sl != std::wstring::npos && sl + 1 < rec.original_path.size())
        ? rec.original_path.substr(sl + 1)
        : rec.original_path;
    it.meta_i_path = rec.meta_i_path.empty() ? DeriveMetaIPathFromDataR(rec.data_r_path) : rec.meta_i_path;
    it.data_r_path = rec.data_r_path;
    const DWORD attr = GetFileAttributesW(rec.data_r_path.c_str());
    it.is_directory = (attr != INVALID_FILE_ATTRIBUTES)
        ? ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0)
        : rec.is_directory;
    return it;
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

namespace {

uint64_t PackFt64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::wstring LeafNameOfLocal(const std::wstring& raw) {
    std::wstring s = raw;
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    const size_t sep = s.find_last_of(L"\\/");
    return (sep != std::wstring::npos) ? s.substr(sep + 1) : s;
}

uint64_t ComputeLocalSubtreeBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return 0;
    uint64_t sum = 0;
    std::wstring clean = path;
    while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) clean.pop_back();
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((clean + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
                    sum += ComputeLocalSubtreeBytes(core::JoinPath(clean, fd.cFileName));
                }
            } else {
                sum += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return sum;
}

struct CopyExProgressCtx {
    const TransferByteProgressFn* fn = nullptr;
    uint64_t base_done = 0;
    uint64_t total_bytes = 0;
    bool cancelled = false;
};

DWORD CALLBACK CopyFileProgressThunk(LARGE_INTEGER /*total_file*/,
                                     LARGE_INTEGER transferred_file,
                                     LARGE_INTEGER /*stream_size*/,
                                     LARGE_INTEGER /*stream_transferred*/,
                                     DWORD /*stream_num*/,
                                     DWORD /*reason*/,
                                     HANDLE /*hsrc*/,
                                     HANDLE /*hdst*/,
                                     LPVOID data) {
    auto* ctx = static_cast<CopyExProgressCtx*>(data);
    if (!ctx || !ctx->fn || !(*ctx->fn)) return PROGRESS_CONTINUE;
    const uint64_t cur = ctx->base_done + static_cast<uint64_t>(std::max<LONGLONG>(0, transferred_file.QuadPart));
    if (!(*ctx->fn)(cur, ctx->total_bytes)) {
        ctx->cancelled = true;
        return PROGRESS_CANCEL;
    }
    return PROGRESS_CONTINUE;
}

bool RemoveExistingConflictTargetSafely(const std::wstring& target_path) {
    const auto rec_res = DeletePathsToRecycleBin(nullptr, {target_path});
    if (rec_res.ok && GetFileAttributesW(target_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    const DWORD attr = GetFileAttributesW(target_path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return true;
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (attr & FILE_ATTRIBUTE_READONLY) {
            SetFileAttributesW(target_path.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
        return DeleteFileW(target_path.c_str()) != FALSE;
    }
    return DeletePathsPermanently(nullptr, {target_path}, true).ok &&
           GetFileAttributesW(target_path.c_str()) == INVALID_FILE_ATTRIBUTES;
}

} // namespace

TransferExecutionStats CopyOrMovePathsWithConflictResolver(
    const std::vector<std::wstring>& sources,
    const std::wstring& dest_dir,
    bool is_move,
    const ConflictResolverFn& on_conflict,
    const TransferByteProgressFn& on_progress) {
    TransferExecutionStats stats;
    if (sources.empty() || dest_dir.empty()) {
        stats.message = L"缺少源路径或目标目录";
        return stats;
    }

    const DWORD dest_root_attr = GetFileAttributesW(dest_dir.c_str());
    if (dest_root_attr == INVALID_FILE_ATTRIBUTES || (dest_root_attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        stats.message = L"目标目录不存在或不可访问";
        return stats;
    }

    // Safety guardrail: prevent copying or moving a directory into itself or any of its descendants
    for (const auto& s : sources) {
        const DWORD sattr = GetFileAttributesW(s.c_str());
        if (sattr == INVALID_FILE_ATTRIBUTES) {
            stats.message = L"源文件或文件夹不存在";
            return stats;
        }
        if ((sattr & FILE_ATTRIBUTE_DIRECTORY) != 0 && IsPathInsideOrEqual(dest_dir, s)) {
            stats.message = L"无法将文件夹复制或移动到它自身内部";
            return stats;
        }
    }

    uint64_t total_bytes = 0;
    for (const auto& s : sources) {
        total_bytes += ComputeLocalSubtreeBytes(s);
    }
    uint64_t done_bytes = 0;
    if (on_progress && !on_progress(0, total_bytes)) {
        stats.cancelled = true;
        stats.message = L"操作已取消";
        return stats;
    }

    bool has_sticky_file = false;
    ConflictAction sticky_file_action = ConflictAction::OverwriteOrMerge;
    bool has_sticky_folder = false;
    ConflictAction sticky_folder_action = ConflictAction::OverwriteOrMerge;
    bool has_sticky_mismatch = false;
    ConflictAction sticky_mismatch_action = ConflictAction::KeepBoth;

    enum class SubtreeFilePolicy : uint8_t {
        Prompt = 0,
        OverwriteAll = 1,
        SkipAll = 2
    };

    auto suggest_unique_in_dir = [](const std::wstring& parent, const std::wstring& leaf, bool is_dir) {
        return ResolveUniqueChildItemName(leaf, is_dir, [&](const std::wstring& cand) {
            return GetFileAttributesW(core::JoinPath(parent, cand).c_str()) != INVALID_FILE_ATTRIBUTES;
        });
    };

    auto copy_or_move_single_file = [&](const std::wstring& src_file,
                                        const std::wstring& dst_file,
                                        uint64_t file_sz,
                                        bool allow_overwrite) -> bool {
        if (on_progress && !on_progress(done_bytes, total_bytes)) {
            stats.cancelled = true;
            stats.message = L"操作已取消";
            return false;
        }
        if (allow_overwrite) {
            const DWORD dattr = GetFileAttributesW(dst_file.c_str());
            if (dattr != INVALID_FILE_ATTRIBUTES && (dattr & FILE_ATTRIBUTE_READONLY) != 0) {
                SetFileAttributesW(dst_file.c_str(), dattr & ~FILE_ATTRIBUTE_READONLY);
            }
        }
        if (is_move) {
            const DWORD mv_flags = allow_overwrite ? MOVEFILE_REPLACE_EXISTING : 0;
            if (MoveFileExW(src_file.c_str(), dst_file.c_str(), mv_flags)) {
                done_bytes += file_sz;
                ++stats.transferred_items;
                if (on_progress && !on_progress(done_bytes, total_bytes)) {
                    stats.cancelled = true;
                    stats.message = L"操作已取消";
                    return false;
                }
                return true;
            }
            if (GetLastError() != ERROR_NOT_SAME_DEVICE) {
                // Fall through to CopyFileExW + DeleteFileW if cross-filesystem or special reparse mount
            }
        }

        CopyExProgressCtx pctx{&on_progress, done_bytes, total_bytes, false};
        BOOL cancel_flag = FALSE;
        const DWORD cp_flags = allow_overwrite ? 0 : COPY_FILE_FAIL_IF_EXISTS;
        if (!CopyFileExW(src_file.c_str(), dst_file.c_str(),
                         on_progress ? &CopyFileProgressThunk : nullptr,
                         &pctx, &cancel_flag, cp_flags)) {
            if (pctx.cancelled) {
                stats.cancelled = true;
                stats.message = L"操作已取消";
            } else {
                stats.message = L"复制文件失败：" + LeafNameOfLocal(src_file);
            }
            return false;
        }
        if (is_move) {
            const DWORD sattr = GetFileAttributesW(src_file.c_str());
            if (sattr != INVALID_FILE_ATTRIBUTES && (sattr & FILE_ATTRIBUTE_READONLY) != 0) {
                SetFileAttributesW(src_file.c_str(), sattr & ~FILE_ATTRIBUTE_READONLY);
            }
            if (!DeleteFileW(src_file.c_str())) {
                stats.message = L"已复制目标文件，但清理源文件失败：" + LeafNameOfLocal(src_file);
                return false;
            }
        }
        done_bytes += file_sz;
        ++stats.transferred_items;
        if (on_progress && !on_progress(done_bytes, total_bytes)) {
            stats.cancelled = true;
            stats.message = L"操作已取消";
            return false;
        }
        return true;
    };

    std::function<bool(const std::wstring&, const std::wstring&, const std::wstring&,
                       SubtreeFilePolicy, bool, std::wstring*)> transfer_node;

    transfer_node = [&](const std::wstring& src_path,
                        const std::wstring& dst_parent,
                        const std::wstring& desired_leaf,
                        SubtreeFilePolicy file_policy,
                        bool is_top_level,
                        std::wstring* out_final_dst) -> bool {
        if (on_progress && !on_progress(done_bytes, total_bytes)) {
            stats.cancelled = true;
            stats.message = L"操作已取消";
            return false;
        }

        WIN32_FILE_ATTRIBUTE_DATA src_fad{};
        if (!GetFileAttributesExW(src_path.c_str(), GetFileExInfoStandard, &src_fad)) {
            stats.message = L"读取源路径失败：" + desired_leaf;
            return false;
        }
        const bool src_is_dir = (src_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const uint64_t src_sz = src_is_dir
            ? 0ULL
            : ((static_cast<uint64_t>(src_fad.nFileSizeHigh) << 32) | src_fad.nFileSizeLow);
        const uint64_t src_ft = PackFt64(src_fad.ftLastWriteTime);

        std::wstring dst_path = core::JoinPath(dst_parent, desired_leaf);

        // Same-directory self-copy / self-move handling at top level
        if (is_top_level) {
            const std::wstring norm_src_par = core::ToLowerFast(core::NormalizeDirectoryPath(core::ParentDirectoryPath(src_path)));
            const std::wstring norm_dst_par = core::ToLowerFast(core::NormalizeDirectoryPath(dst_parent));
            if (!norm_src_par.empty() && norm_src_par == norm_dst_par &&
                core::ToLowerFast(LeafNameOfLocal(src_path)) == core::ToLowerFast(desired_leaf)) {
                if (is_move) {
                    ++stats.skipped_items;
                    return true;
                }
                const std::wstring copy_leaf = suggest_unique_in_dir(dst_parent, desired_leaf, src_is_dir);
                dst_path = core::JoinPath(dst_parent, copy_leaf);
            }
        }

        WIN32_FILE_ATTRIBUTE_DATA dst_fad{};
        const bool dst_exists = GetFileAttributesExW(dst_path.c_str(), GetFileExInfoStandard, &dst_fad) != FALSE;

        if (!dst_exists) {
            if (!src_is_dir) {
                if (!copy_or_move_single_file(src_path, dst_path, src_sz, false)) return false;
                if (out_final_dst) *out_final_dst = dst_path;
                return true;
            }
            // Fast O(1) same-volume directory move when destination does not exist!
            if (is_move && MoveFileExW(src_path.c_str(), dst_path.c_str(), 0)) {
                done_bytes += ComputeLocalSubtreeBytes(dst_path);
                ++stats.transferred_items;
                if (out_final_dst) *out_final_dst = dst_path;
                if (on_progress && !on_progress(done_bytes, total_bytes)) {
                    stats.cancelled = true;
                    stats.message = L"操作已取消";
                    return false;
                }
                return true;
            }
            if (!CreateDirectoryW(dst_path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
                stats.message = L"无法创建目标文件夹：" + LeafNameOfLocal(dst_path);
                return false;
            }
            std::wstring clean_src = src_path;
            while (clean_src.size() > 3 && (clean_src.back() == L'\\' || clean_src.back() == L'/')) clean_src.pop_back();
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((clean_src + L"\\*").c_str(), &fd);
            bool any_child_skipped = false;
            if (h != INVALID_HANDLE_VALUE) {
                std::vector<std::wstring> children;
                do {
                    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                    children.emplace_back(fd.cFileName);
                } while (FindNextFileW(h, &fd));
                FindClose(h);
                for (const auto& cname : children) {
                    const size_t sk_before = stats.skipped_items;
                    if (!transfer_node(core::JoinPath(clean_src, cname), dst_path, cname, file_policy, false, nullptr)) {
                        return false;
                    }
                    if (stats.skipped_items > sk_before) any_child_skipped = true;
                }
            }
            if (is_move && !any_child_skipped) {
                RemoveDirectoryW(clean_src.c_str());
            }
            ++stats.transferred_items;
            if (out_final_dst) *out_final_dst = dst_path;
            return true;
        }

        // Destination already exists -> classify exact collision kind!
        const bool dst_is_dir = (dst_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const uint64_t dst_sz = dst_is_dir
            ? 0ULL
            : ((static_cast<uint64_t>(dst_fad.nFileSizeHigh) << 32) | dst_fad.nFileSizeLow);
        const uint64_t dst_ft = PackFt64(dst_fad.ftLastWriteTime);

        ConflictKind ckind = ConflictKind::FileOverwrite;
        if (!src_is_dir && !dst_is_dir) ckind = ConflictKind::FileOverwrite;
        else if (src_is_dir && dst_is_dir) ckind = ConflictKind::FolderMerge;
        else if (!src_is_dir && dst_is_dir) ckind = ConflictKind::TypeMismatchFileOverDir;
        else ckind = ConflictKind::TypeMismatchDirOverFile;

        ConflictAction action = ConflictAction::Cancel;
        if (ckind == ConflictKind::FileOverwrite) {
            if (file_policy == SubtreeFilePolicy::OverwriteAll) {
                action = ConflictAction::OverwriteOrMerge;
            } else if (file_policy == SubtreeFilePolicy::SkipAll) {
                action = ConflictAction::Skip;
            } else if (has_sticky_file) {
                action = sticky_file_action;
            } else if (on_conflict) {
                TransferConflictInfo info;
                info.kind = ckind;
                info.is_move = is_move;
                info.item_name = desired_leaf;
                info.source_display_path = src_path;
                info.dest_display_path = dst_path;
                info.source_size_bytes = src_sz;
                info.dest_size_bytes = dst_sz;
                info.source_modified_ft = src_ft;
                info.dest_modified_ft = dst_ft;
                info.suggested_keep_both_name = suggest_unique_in_dir(dst_parent, desired_leaf, false);
                const auto res = on_conflict(info);
                action = res.action;
                if (res.apply_to_all && action != ConflictAction::Cancel) {
                    has_sticky_file = true;
                    sticky_file_action = action;
                }
            }
        } else if (ckind == ConflictKind::FolderMerge) {
            if (file_policy == SubtreeFilePolicy::OverwriteAll) {
                action = ConflictAction::MergeAndOverwriteFiles;
            } else if (file_policy == SubtreeFilePolicy::SkipAll) {
                action = ConflictAction::MergeAndSkipFiles;
            } else if (has_sticky_folder) {
                action = sticky_folder_action;
            } else if (on_conflict) {
                TransferConflictInfo info;
                info.kind = ckind;
                info.is_move = is_move;
                info.item_name = desired_leaf;
                info.source_display_path = src_path;
                info.dest_display_path = dst_path;
                info.source_modified_ft = src_ft;
                info.dest_modified_ft = dst_ft;
                info.suggested_keep_both_name = suggest_unique_in_dir(dst_parent, desired_leaf, true);
                const auto res = on_conflict(info);
                action = res.action;
                if (res.apply_to_all && action != ConflictAction::Cancel) {
                    has_sticky_folder = true;
                    sticky_folder_action = action;
                    if (action == ConflictAction::MergeAndOverwriteFiles) {
                        has_sticky_file = true;
                        sticky_file_action = ConflictAction::OverwriteOrMerge;
                    } else if (action == ConflictAction::MergeAndSkipFiles) {
                        has_sticky_file = true;
                        sticky_file_action = ConflictAction::Skip;
                    }
                }
            }
        } else {
            if (has_sticky_mismatch) {
                action = sticky_mismatch_action;
            } else if (on_conflict) {
                TransferConflictInfo info;
                info.kind = ckind;
                info.is_move = is_move;
                info.item_name = desired_leaf;
                info.source_display_path = src_path;
                info.dest_display_path = dst_path;
                info.source_size_bytes = src_sz;
                info.dest_size_bytes = dst_sz;
                info.source_modified_ft = src_ft;
                info.dest_modified_ft = dst_ft;
                info.suggested_keep_both_name = suggest_unique_in_dir(dst_parent, desired_leaf, src_is_dir);
                const auto res = on_conflict(info);
                action = res.action;
                if (res.apply_to_all && action != ConflictAction::Cancel) {
                    has_sticky_mismatch = true;
                    sticky_mismatch_action = action;
                }
            }
        }

        if (action == ConflictAction::Cancel) {
            stats.cancelled = true;
            stats.message = L"操作已取消";
            return false;
        }
        if (action == ConflictAction::Skip) {
            ++stats.skipped_items;
            return true;
        }
        if (action == ConflictAction::KeepBoth) {
            const std::wstring alt_leaf = suggest_unique_in_dir(dst_parent, desired_leaf, src_is_dir);
            return transfer_node(src_path, dst_parent, alt_leaf, file_policy, false, out_final_dst);
        }

        if (ckind == ConflictKind::TypeMismatchFileOverDir ||
            ckind == ConflictKind::TypeMismatchDirOverFile) {
            if (!RemoveExistingConflictTargetSafely(dst_path)) {
                stats.message = L"无法替换目标同名冲突项：" + desired_leaf;
                return false;
            }
            return transfer_node(src_path, dst_parent, desired_leaf, file_policy, false, out_final_dst);
        }

        if (!src_is_dir) {
            if (!copy_or_move_single_file(src_path, dst_path, src_sz, true)) return false;
            if (out_final_dst) *out_final_dst = dst_path;
            return true;
        }

        // FolderMerge execution
        SubtreeFilePolicy sub_policy = file_policy;
        if (action == ConflictAction::MergeAndOverwriteFiles) sub_policy = SubtreeFilePolicy::OverwriteAll;
        else if (action == ConflictAction::MergeAndSkipFiles) sub_policy = SubtreeFilePolicy::SkipAll;

        std::wstring clean_src = src_path;
        while (clean_src.size() > 3 && (clean_src.back() == L'\\' || clean_src.back() == L'/')) clean_src.pop_back();
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((clean_src + L"\\*").c_str(), &fd);
        bool any_child_skipped = false;
        if (h != INVALID_HANDLE_VALUE) {
            std::vector<std::wstring> children;
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                children.emplace_back(fd.cFileName);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            for (const auto& cname : children) {
                const size_t sk_before = stats.skipped_items;
                if (!transfer_node(core::JoinPath(clean_src, cname), dst_path, cname, sub_policy, false, nullptr)) {
                    return false;
                }
                if (stats.skipped_items > sk_before) any_child_skipped = true;
            }
        }
        if (is_move && !any_child_skipped) {
            RemoveDirectoryW(clean_src.c_str());
        }
        ++stats.transferred_items;
        if (out_final_dst) *out_final_dst = dst_path;
        return true;
    };

    for (const auto& s : sources) {
        const std::wstring leaf = LeafNameOfLocal(s);
        std::wstring final_dst;
        const size_t sk_before = stats.skipped_items;
        if (!transfer_node(s, dest_dir, leaf, SubtreeFilePolicy::Prompt, true, &final_dst)) {
            return stats;
        }
        // Only record single-step Undo move when the item was cleanly moved without colliding/merging over existing data
        if (is_move && stats.skipped_items == sk_before && !final_dst.empty() &&
            GetFileAttributesW(s.c_str()) == INVALID_FILE_ATTRIBUTES) {
            stats.completed_top_moves.emplace_back(s, final_dst);
        }
    }

    stats.ok = true;
    return stats;
}

OpResult DeletePathsToRecycleBin(HWND owner,
                                 const std::vector<std::wstring>& paths,
                                 std::vector<RecycledItemRecord>* out_recycled) {
    OpResult res;
    if (out_recycled) out_recycled->clear();
    if (paths.empty()) return res;

    std::vector<std::pair<std::wstring, bool>> pre_info;
    std::unordered_set<std::wstring> target_orig_lower;
    std::unordered_set<std::wstring> preexisting_r_lower;
    if (out_recycled) {
        pre_info.reserve(paths.size());
        for (const auto& p : paths) {
            const std::wstring norm_p = core::ExpandLocalShortPath(core::NormalizeDirectoryPath(p));
            const DWORD attr = GetFileAttributesW(norm_p.c_str());
            const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
            pre_info.emplace_back(norm_p, is_dir);
            if (!norm_p.empty()) target_orig_lower.insert(core::ToLowerFast(norm_p));
        }
        for (const auto& existing : EnumerateSystemRecycleBin()) {
            if (target_orig_lower.contains(core::ToLowerFast(existing.original_path))) {
                preexisting_r_lower.insert(core::ToLowerFast(existing.data_r_path));
            }
        }
    }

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

    DWORD sink_cookie = 0;
    RecycleDeleteProgressSink* sink = nullptr;
    if (out_recycled) {
        sink = new RecycleDeleteProgressSink();
        if (FAILED(op->Advise(sink, &sink_cookie))) {
            sink->Release();
            sink = nullptr;
            sink_cookie = 0;
        }
    }

    HRESULT hr = op->DeleteItems(items.Get());
    if (SUCCEEDED(hr)) hr = op->PerformOperations();

    std::vector<RecycledItemRecord> sink_records;
    if (sink) {
        if (sink_cookie != 0) op->Unadvise(sink_cookie);
        sink_records = std::move(sink->captured);
        sink->Release();
        sink = nullptr;
    }

    BOOL aborted = FALSE;
    op->GetAnyOperationsAborted(&aborted);
    res.ok = SUCCEEDED(hr) && !aborted;
    if (!res.ok) {
        res.win32_error = static_cast<uint32_t>(hr);
        res.message = aborted ? L"已取消移入回收站" : L"移入回收站失败";
    }

    if (out_recycled && (res.ok || !sink_records.empty())) {
        std::unordered_set<std::wstring> captured_orig_lower;
        std::unordered_set<std::wstring> claimed_r_lower = preexisting_r_lower;
        for (auto& rec : sink_records) {
            captured_orig_lower.insert(core::ToLowerFast(rec.original_path));
            claimed_r_lower.insert(core::ToLowerFast(rec.data_r_path));
            out_recycled->push_back(std::move(rec));
        }

        // Fallback scan for any deleted item where shell namespace did not report `psiNewlyCreated`
        bool need_fallback_scan = false;
        for (const auto& [norm_p, _] : pre_info) {
            if (!norm_p.empty() &&
                !captured_orig_lower.contains(core::ToLowerFast(norm_p)) &&
                GetFileAttributesW(norm_p.c_str()) == INVALID_FILE_ATTRIBUTES) {
                need_fallback_scan = true;
                break;
            }
        }
        if (need_fallback_scan) {
            const auto after_bin = EnumerateSystemRecycleBin();
            for (const auto& [norm_p, was_dir] : pre_info) {
                const std::wstring low_p = core::ToLowerFast(norm_p);
                if (low_p.empty() || captured_orig_lower.contains(low_p)) continue;
                if (GetFileAttributesW(norm_p.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
                for (const auto& rb : after_bin) {
                    const std::wstring low_r = core::ToLowerFast(rb.data_r_path);
                    if (claimed_r_lower.contains(low_r)) continue;
                    if (core::ToLowerFast(rb.original_path) == low_p) {
                        claimed_r_lower.insert(low_r);
                        captured_orig_lower.insert(low_p);
                        out_recycled->push_back({rb.original_path, rb.meta_i_path, rb.data_r_path,
                                                 rb.is_directory || was_dir});
                        break;
                    }
                }
            }
        }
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

std::wstring ResolveUniqueChildItemName(const std::wstring& base_name,
                                        bool is_directory,
                                        const std::function<bool(const std::wstring&)>& exists_fn) {
    if (!exists_fn || !exists_fn(base_name)) {
        return base_name;
    }
    const size_t stem_len = core::ComputeRenameStemLength(base_name, is_directory);
    const std::wstring stem = base_name.substr(0, stem_len);
    const std::wstring ext = base_name.substr(stem_len);

    for (int i = 2; i < 10000; ++i) {
        const std::wstring cand = stem + L" (" + std::to_wstring(i) + L")" + ext;
        if (!exists_fn(cand)) return cand;
    }
    return base_name;
}

std::wstring ResolveUniqueChildFileName(const std::wstring& base_file_name,
                                        const std::function<bool(const std::wstring&)>& exists_fn) {
    return ResolveUniqueChildItemName(base_file_name, false, exists_fn);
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

bool UndoManager::CoalesceFreshCreatedRename(const std::wstring& initial_created_path,
                                             const std::wstring& renamed_path) {
    if (undo_.empty() || initial_created_path.empty() || renamed_path.empty()) return false;
    auto& top = undo_.back();
    if ((top.kind == UndoKind::NewFolder || top.kind == UndoKind::NewFile) &&
        core::ToLowerFast(core::NormalizeDirectoryPath(top.after_path)) ==
            core::ToLowerFast(core::NormalizeDirectoryPath(initial_created_path))) {
        top.after_path = renamed_path;
        redo_.clear();
        return true;
    }
    return false;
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
        if (!rec.batch_moves.empty()) {
            size_t ok_cnt = 0;
            for (auto it = rec.batch_moves.rbegin(); it != rec.batch_moves.rend(); ++it) {
                const DWORD attr = GetFileAttributesW(it->second.c_str());
                const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
                if (MovePathWithCrossVolumeFallback(it->second, it->first, is_dir)) {
                    ++ok_cnt;
                }
            }
            if (ok_cnt > 0) {
                res.ok = true;
                res.created_or_target_path = rec.batch_moves.front().first;
                res.message = L"已撤销移动 (" + std::to_wstring(ok_cnt) + L" 项)";
                redo_.push_back(std::move(rec));
            } else {
                res.win32_error = GetLastError();
                res.message = L"撤销批量移动失败";
            }
        } else {
            const DWORD attr = GetFileAttributesW(rec.after_path.c_str());
            const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
            const bool moved_ok = (rec.kind == UndoKind::Rename)
                ? (MoveFileExW(rec.after_path.c_str(), rec.before_path.c_str(), 0) != FALSE)
                : MovePathWithCrossVolumeFallback(rec.after_path, rec.before_path, is_dir);
            if (moved_ok) {
                res.ok = true;
                res.created_or_target_path = rec.before_path;
                res.message = (rec.kind == UndoKind::Rename) ? L"已撤销重命名" : L"已撤销移动";
                redo_.push_back(std::move(rec));
            } else {
                res.win32_error = GetLastError();
                res.message = L"撤销移动/重命名失败";
            }
        }
    } else if (rec.kind == UndoKind::NewFolder) {
        if (RemoveDirectoryW(rec.after_path.c_str())) {
            res.ok = true;
            res.message = L"已撤销新建文件夹";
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
            res.message = L"已撤销新建文件";
            redo_.push_back(std::move(rec));
        } else {
            res.win32_error = GetLastError();
            res.message = L"撤销新建文件失败";
        }
    } else if (rec.kind == UndoKind::RecycleDelete) {
        std::vector<RecycleBinItem> to_restore;
        to_restore.reserve(rec.recycled_items.size());
        for (const auto& ri : rec.recycled_items) {
            if (!ri.data_r_path.empty()) {
                if (GetFileAttributesW(ri.data_r_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    to_restore.push_back(BuildRecycleItemFromRecord(ri));
                }
            } else if (!ri.original_path.empty()) {
                const std::wstring low_orig = core::ToLowerFast(
                    core::ExpandLocalShortPath(core::NormalizeDirectoryPath(ri.original_path)));
                for (const auto& rb : EnumerateSystemRecycleBin()) {
                    if (core::ToLowerFast(core::ExpandLocalShortPath(rb.original_path)) == low_orig) {
                        to_restore.push_back(rb);
                        break;
                    }
                }
            }
        }
        if (to_restore.empty()) {
            res.message = L"无法撤销删除：文件已不在回收站中（可能已被彻底删除或手动还原）";
            return res;
        }
        std::vector<std::wstring> actual_restored;
        const auto rres = RestoreRecycleBinItems(to_restore, &actual_restored);
        if (rres.ok && !actual_restored.empty()) {
            rec.restored_paths = actual_restored;
            res.ok = true;
            res.created_or_target_path = actual_restored.front();
            res.message = L"已从回收站撤销删除 (" + std::to_wstring(actual_restored.size()) + L" 项)";
            redo_.push_back(std::move(rec));
        } else {
            res.win32_error = rres.win32_error;
            res.message = rres.message.empty() ? L"从回收站撤销删除失败" : rres.message;
        }
    } else if (rec.kind == UndoKind::RecycleRestore) {
        std::vector<std::wstring> existing_paths;
        existing_paths.reserve(rec.restored_paths.size());
        for (const auto& p : rec.restored_paths) {
            if (!p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                existing_paths.push_back(p);
            }
        }
        if (existing_paths.empty()) {
            res.message = L"无法撤销还原：还原后的文件已被移动或删除";
            return res;
        }
        std::vector<RecycledItemRecord> fresh_recycled;
        const auto dres = DeletePathsToRecycleBin(nullptr, existing_paths, &fresh_recycled);
        if (dres.ok && !fresh_recycled.empty()) {
            rec.recycled_items = std::move(fresh_recycled);
            res.ok = true;
            res.message = L"已撤销还原并重新移回回收站 (" + std::to_wstring(rec.recycled_items.size()) + L" 项)";
            redo_.push_back(std::move(rec));
        } else {
            res.win32_error = dres.win32_error;
            res.message = dres.message.empty() ? L"撤销回收站还原失败" : dres.message;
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
        if (!rec.batch_moves.empty()) {
            size_t ok_cnt = 0;
            for (const auto& [before_p, after_p] : rec.batch_moves) {
                const DWORD attr = GetFileAttributesW(before_p.c_str());
                const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
                if (MovePathWithCrossVolumeFallback(before_p, after_p, is_dir)) {
                    ++ok_cnt;
                }
            }
            if (ok_cnt > 0) {
                res.ok = true;
                res.created_or_target_path = rec.batch_moves.front().second;
                res.message = L"已重做移动 (" + std::to_wstring(ok_cnt) + L" 项)";
                undo_.push_back(std::move(rec));
            } else {
                res.win32_error = GetLastError();
                res.message = L"重做批量移动失败";
            }
        } else {
            const DWORD attr = GetFileAttributesW(rec.before_path.c_str());
            const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
            const bool moved_ok = (rec.kind == UndoKind::Rename)
                ? (MoveFileExW(rec.before_path.c_str(), rec.after_path.c_str(), 0) != FALSE)
                : MovePathWithCrossVolumeFallback(rec.before_path, rec.after_path, is_dir);
            if (moved_ok) {
                res.ok = true;
                res.created_or_target_path = rec.after_path;
                res.message = L"已重做操作";
                undo_.push_back(std::move(rec));
            } else {
                res.win32_error = GetLastError();
                res.message = L"重做失败";
            }
        }
    } else if (rec.kind == UndoKind::NewFolder) {
        if (CreateDirectoryW(rec.after_path.c_str(), nullptr)) {
            res.ok = true;
            res.created_or_target_path = rec.after_path;
            res.message = L"已重做新建文件夹";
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
                res.created_or_target_path = rec.after_path;
                res.message = L"已重做新建文件";
                undo_.push_back(std::move(rec));
            } else {
                DeleteFileW(rec.after_path.c_str());
                res.message = L"重做新建文件写入失败";
            }
        } else {
            res.win32_error = GetLastError();
            res.message = L"重做新建文件失败";
        }
    } else if (rec.kind == UndoKind::RecycleDelete) {
        std::vector<std::wstring> to_recycle;
        for (const auto& p : rec.restored_paths) {
            if (!p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
                to_recycle.push_back(p);
            }
        }
        if (to_recycle.empty()) {
            for (const auto& ri : rec.recycled_items) {
                if (!ri.original_path.empty() &&
                    GetFileAttributesW(ri.original_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    to_recycle.push_back(ri.original_path);
                }
            }
        }
        if (to_recycle.empty()) {
            res.message = L"无法重做删除：目标文件已不存在";
            return res;
        }
        std::vector<RecycledItemRecord> fresh_recycled;
        const auto dres = DeletePathsToRecycleBin(nullptr, to_recycle, &fresh_recycled);
        if (dres.ok && !fresh_recycled.empty()) {
            rec.recycled_items = std::move(fresh_recycled);
            rec.restored_paths.clear();
            res.ok = true;
            res.message = L"已重做移入回收站 (" + std::to_wstring(rec.recycled_items.size()) + L" 项)";
            undo_.push_back(std::move(rec));
        } else {
            res.win32_error = dres.win32_error;
            res.message = dres.message.empty() ? L"重做移入回收站失败" : dres.message;
        }
    } else if (rec.kind == UndoKind::RecycleRestore) {
        std::vector<RecycleBinItem> to_restore;
        for (const auto& ri : rec.recycled_items) {
            if (!ri.data_r_path.empty() &&
                GetFileAttributesW(ri.data_r_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                to_restore.push_back(BuildRecycleItemFromRecord(ri));
            }
        }
        if (to_restore.empty()) {
            res.message = L"无法重做还原：文件已不在回收站中";
            return res;
        }
        std::vector<std::wstring> actual_restored;
        const auto rres = RestoreRecycleBinItems(to_restore, &actual_restored);
        if (rres.ok && !actual_restored.empty()) {
            rec.restored_paths = actual_restored;
            res.ok = true;
            res.created_or_target_path = actual_restored.front();
            res.message = L"已重做从回收站还原 (" + std::to_wstring(actual_restored.size()) + L" 项)";
            undo_.push_back(std::move(rec));
        } else {
            res.win32_error = rres.win32_error;
            res.message = rres.message.empty() ? L"重做回收站还原失败" : rres.message;
        }
    }
    return res;
}

} // namespace blink::ops
