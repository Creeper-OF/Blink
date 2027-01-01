#include "BlinkWindow.h"
#include "BatchRenameDialog.h"
#include "ConflictDialog.h"
#include "DragDrop.h"
#include "PropertiesDialog.h"
#include "RemoteDialog.h"
#include "RemoteManagerDialog.h"
#include "RemoteThumbnailPipeline.h"
#include "ShareManagerDialog.h"

#include "Blink/FileOps/RecycleBinOps.h"
#include "Blink/FileOps/ShellNewTemplates.h"
#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <shellapi.h>
#include <shlobj.h>
#include <winioctl.h>

namespace blink::app {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

D2D1_RECT_F ToD2D(const ui::RectF& r) {
    return D2D1::RectF(r.left, r.top, r.right, r.bottom);
}

D2D1_ROUNDED_RECT ToRounded(const ui::RectF& r, float radius) {
    return D2D1::RoundedRect(ToD2D(r), radius, radius);
}

} // namespace

namespace {

std::vector<RemoteDragItem> ExpandLocalRecycleClipItems(const std::vector<RemoteDragItem>& roots) {
    std::vector<RemoteDragItem> out;
    out.reserve(roots.size() * 4);
    constexpr size_t kMaxItems = 20000;
    constexpr int kMaxDepth = 32;

    std::function<void(const std::wstring&, const std::wstring&, bool, uint64_t, int)> walk =
        [&](const std::wstring& rel_name, const std::wstring& disk_path, bool is_dir, uint64_t sz, int depth) {
            if (out.size() >= kMaxItems || disk_path.empty()) return;
            out.push_back({rel_name, disk_path, is_dir, sz});
            if (!is_dir || depth >= kMaxDepth) return;

            WIN32_FIND_DATAW fd{};
            const std::wstring pat = core::JoinPath(disk_path, L"*");
            HANDLE h = FindFirstFileExW(
                pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE) return;
            do {
                if (out.size() >= kMaxItems) break;
                if (fd.cFileName[0] == L'.' &&
                    (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                    continue;
                }
                const bool child_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (child_dir && (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
                const uint64_t child_sz = child_dir
                    ? 0ULL
                    : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
                walk(rel_name + L"\\" + fd.cFileName,
                     core::JoinPath(disk_path, fd.cFileName),
                     child_dir, child_sz, depth + 1);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        };

    for (const auto& r : roots) {
        if (out.size() >= kMaxItems) break;
        walk(r.name, r.remote_path, r.is_directory, r.size_bytes, 0);
    }
    return out;
}

} // namespace

std::vector<std::wstring> BlinkWindow::SelectedPathsOfActivePane() const {
    std::vector<std::wstring> out;
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return out;
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    for (size_t i = 0; i < pane.selected.size() && i < pane.visible_indices.size(); ++i) {
        if (pane.selected[i]) {
            const std::wstring p = pane.FullPathAtVisible(static_cast<int>(i));
            if (!p.empty()) out.push_back(p);
        }
    }
    if (out.empty() && pane.focused_row >= 0) {
        const std::wstring p = pane.FullPathAtVisible(pane.focused_row);
        if (!p.empty()) out.push_back(p);
    }
    return out;
}

std::vector<ops::RecycleBinItem> BlinkWindow::SelectedRecycleBinItemsOfPane(const FilePane& pane,
                                                                            bool fallback_focus) const {
    std::vector<ops::RecycleBinItem> out;
    if (!pane.IsRecycleBin()) return out;
    for (size_t i = 0; i < pane.selected.size() && i < pane.visible_indices.size(); ++i) {
        if (!pane.selected[i]) continue;
        const uint32_t raw_i = pane.visible_indices[i];
        if (raw_i < pane.recycle_items.size()) {
            out.push_back(pane.recycle_items[raw_i]);
        }
    }
    if (out.empty() && fallback_focus &&
        pane.focused_row >= 0 && pane.focused_row < static_cast<int>(pane.visible_indices.size())) {
        const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(pane.focused_row)];
        if (raw_i < pane.recycle_items.size()) {
            out.push_back(pane.recycle_items[raw_i]);
        }
    }
    return out;
}

void BlinkWindow::StartRecycleToLocalTransfer(std::vector<ops::RecycleBinItem> items,
                                              std::wstring local_dest_dir,
                                              bool consume_from_recycle_bin) {
    if (items.empty() || local_dest_dir.empty()) return;
    if (transfer_active_) {
        status_toast_ = L"当前已有文件传输任务正在进行，请稍候…";
        Render();
        return;
    }

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false);
    transfer_done_bytes_.store(0);
    transfer_total_bytes_.store(0);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    folder_size_cache_.InvalidatePathAndAncestors(local_dest_dir);
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        pending_sidebar_refresh_local_ = local_dest_dir;
    }
    transfer_label_ = (consume_from_recycle_bin ? L"正在从回收站还原 " : L"正在从回收站复制 ") +
                      std::to_wstring(items.size()) + L" 项…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::BackgroundUi,
               [this, target, items = std::move(items), local_dest_dir = std::move(local_dest_dir),
                consume_from_recycle_bin]() {
                   std::vector<std::wstring> created_paths;
                   const auto res = ops::ExtractRecycleBinItemsToDirectory(
                       items, local_dest_dir, consume_from_recycle_bin, &created_paths);
                   if (res.ok && consume_from_recycle_bin && !created_paths.empty()) {
                       std::lock_guard<std::mutex> lock(data_mutex_);
                       ops::UndoRecord urec;
                       urec.kind = ops::UndoKind::RecycleRestore;
                       urec.restored_paths = std::move(created_paths);
                       undo_mgr_.Push(std::move(urec));
                   }
                   {
                       std::lock_guard<std::mutex> lock(data_mutex_);
                       transfer_result_toast_ = res.message.empty()
                           ? (res.ok ? L"已从回收站提取文件" : L"从回收站提取失败")
                           : res.message;
                   }
                   if (target && IsWindow(target)) PostMessageW(target, kMsgTransferDone, 0, 0);
               });
}

void BlinkWindow::StartRecycleToRemoteTransfer(std::vector<ops::RecycleBinItem> items,
                                               int target_remote_idx,
                                               std::wstring target_remote_dir,
                                               bool consume_from_recycle_bin) {
    if (items.empty() || target_remote_idx < 0 || target_remote_idx >= static_cast<int>(remotes_.size())) return;
    if (transfer_active_) {
        status_toast_ = L"当前已有传输任务正在进行，请稍候…";
        Render();
        return;
    }
    ops::RecycleDragSession stage;
    if (!ops::PrepareRecycleBinDragSession(items, stage)) {
        status_toast_ = L"准备回收站上传文件失败";
        Render();
        return;
    }
    const auto prof = remotes_[static_cast<size_t>(target_remote_idx)];
    const std::wstring base_rdir = remote::NormalizeRemotePath(target_remote_dir);

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(0, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = L"正在将回收站中的 " + std::to_wstring(stage.staged_paths.size()) + L" 项上传到远端…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo,
               [this, target, prof, base_rdir, consume_from_recycle_bin,
                session = std::move(stage)]() mutable {
                   enum class SubPolicy : uint8_t { Prompt = 0, OverwriteAll, SkipAll };
                   const bool case_sens = (prof.protocol == remote::RemoteProtocol::Sftp);
                   auto norm_key = [&](const std::wstring& s) {
                       return case_sens ? s : core::ToLowerFast(s);
                   };
                   auto join_remote = [](const std::wstring& dir, const std::wstring& leaf) -> std::wstring {
                       const std::wstring d = remote::NormalizeRemotePath(dir);
                       return (d == L"/") ? (L"/" + leaf) : (d + L"/" + leaf);
                   };

                   std::unordered_map<std::wstring, std::unordered_map<std::wstring, remote::RemoteEntry>> dir_map;
                   auto get_dir_entries = [&](const std::wstring& rdir) -> std::unordered_map<std::wstring, remote::RemoteEntry>& {
                       const std::wstring nd = remote::NormalizeRemotePath(rdir);
                       auto it = dir_map.find(nd);
                       if (it != dir_map.end()) return it->second;
                       auto& mp = dir_map[nd];
                       const auto listed = remote::RemoteList(prof, nd, true);
                       if (listed.ok) {
                           for (const auto& re : listed.entries) {
                               mp[norm_key(re.name)] = re;
                           }
                       }
                       return mp;
                   };

                   bool has_sticky_file = false, has_sticky_dir = false, has_sticky_mm = false;
                   ops::ConflictAction sticky_file = ops::ConflictAction::Cancel;
                   ops::ConflictAction sticky_dir = ops::ConflictAction::Cancel;
                   ops::ConflictAction sticky_mm = ops::ConflictAction::Cancel;
                   size_t skipped_cnt = 0;

                   std::function<bool(const std::wstring&, const std::wstring&, const std::wstring&, SubPolicy, std::wstring&)> upload_node =
                       [&](const std::wstring& local_p, const std::wstring& r_parent, const std::wstring& leaf,
                           SubPolicy fpol, std::wstring& err_out) -> bool {
                           if (transfer_cancel_.load(std::memory_order_relaxed)) {
                               err_out = L"操作已取消";
                               return false;
                           }
                           WIN32_FILE_ATTRIBUTE_DATA fad{};
                           if (!GetFileAttributesExW(local_p.c_str(), GetFileExInfoStandard, &fad)) {
                               err_out = L"待上传暂存文件不存在";
                               return false;
                           }
                           const bool src_is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                           const uint64_t src_sz = src_is_dir
                               ? 0ULL
                               : ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
                           const uint64_t src_ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                                   fad.ftLastWriteTime.dwLowDateTime;

                           auto& siblings = get_dir_entries(r_parent);
                           const std::wstring key = norm_key(leaf);
                           const auto ex_it = siblings.find(key);
                           std::wstring dst_r = join_remote(r_parent, leaf);
                           SubPolicy next_pol = fpol;
                           bool allow_ow = false;

                           if (ex_it != siblings.end()) {
                               const auto ex = ex_it->second;
                               ops::ConflictKind ck = ops::ConflictKind::FileOverwrite;
                               if (!src_is_dir && !ex.is_directory) ck = ops::ConflictKind::FileOverwrite;
                               else if (src_is_dir && ex.is_directory) ck = ops::ConflictKind::FolderMerge;
                               else if (!src_is_dir && ex.is_directory) ck = ops::ConflictKind::TypeMismatchFileOverDir;
                               else ck = ops::ConflictKind::TypeMismatchDirOverFile;

                               auto suggest_alt = [&]() {
                                   return ops::ResolveUniqueChildItemName(leaf, src_is_dir, [&](const std::wstring& cand) {
                                       return siblings.contains(norm_key(cand));
                                   });
                               };

                               ops::ConflictAction act = ops::ConflictAction::Cancel;
                               if (ck == ops::ConflictKind::FileOverwrite) {
                                   if (fpol == SubPolicy::OverwriteAll) act = ops::ConflictAction::OverwriteOrMerge;
                                   else if (fpol == SubPolicy::SkipAll) act = ops::ConflictAction::Skip;
                                   else if (has_sticky_file) act = sticky_file;
                                   else {
                                       ops::TransferConflictInfo info{
                                           ck, consume_from_recycle_bin, leaf, L"回收站\\" + leaf,
                                           remote::FormatRemoteLocationUri(prof, dst_r),
                                           src_sz, ex.size_bytes, src_ft, ex.modified_ft, suggest_alt()
                                       };
                                       const auto cr = PromptTransferConflictFromWorker(info);
                                       act = cr.action;
                                       if (cr.apply_to_all && act != ops::ConflictAction::Cancel) {
                                           has_sticky_file = true; sticky_file = act;
                                       }
                                   }
                               } else if (ck == ops::ConflictKind::FolderMerge) {
                                   if (fpol == SubPolicy::OverwriteAll) act = ops::ConflictAction::MergeAndOverwriteFiles;
                                   else if (fpol == SubPolicy::SkipAll) act = ops::ConflictAction::MergeAndSkipFiles;
                                   else if (has_sticky_dir) act = sticky_dir;
                                   else {
                                       ops::TransferConflictInfo info{
                                           ck, consume_from_recycle_bin, leaf, L"回收站\\" + leaf,
                                           remote::FormatRemoteLocationUri(prof, dst_r),
                                           0, 0, src_ft, ex.modified_ft, suggest_alt()
                                       };
                                       const auto cr = PromptTransferConflictFromWorker(info);
                                       act = cr.action;
                                       if (cr.apply_to_all && act != ops::ConflictAction::Cancel) {
                                           has_sticky_dir = true; sticky_dir = act;
                                           if (act == ops::ConflictAction::MergeAndOverwriteFiles) {
                                               has_sticky_file = true; sticky_file = ops::ConflictAction::OverwriteOrMerge;
                                           } else if (act == ops::ConflictAction::MergeAndSkipFiles) {
                                               has_sticky_file = true; sticky_file = ops::ConflictAction::Skip;
                                           }
                                       }
                                   }
                               } else {
                                   if (has_sticky_mm) act = sticky_mm;
                                   else {
                                       ops::TransferConflictInfo info{
                                           ck, consume_from_recycle_bin, leaf, L"回收站\\" + leaf,
                                           remote::FormatRemoteLocationUri(prof, dst_r),
                                           src_sz, ex.size_bytes, src_ft, ex.modified_ft, suggest_alt()
                                       };
                                       const auto cr = PromptTransferConflictFromWorker(info);
                                       act = cr.action;
                                       if (cr.apply_to_all && act != ops::ConflictAction::Cancel) {
                                           has_sticky_mm = true; sticky_mm = act;
                                       }
                                   }
                               }

                               if (act == ops::ConflictAction::Cancel) { err_out = L"传输已取消"; return false; }
                               if (act == ops::ConflictAction::Skip) { ++skipped_cnt; return true; }
                               if (act == ops::ConflictAction::KeepBoth) {
                                   const std::wstring alt = suggest_alt();
                                   return upload_node(local_p, r_parent, alt, fpol, err_out);
                               }
                               if (ck == ops::ConflictKind::TypeMismatchFileOverDir ||
                                   ck == ops::ConflictKind::TypeMismatchDirOverFile) {
                                   const auto dr = remote::RemoteDeleteRecursive(prof, dst_r, ex.is_directory);
                                   if (!dr.ok) { err_out = dr.message; return false; }
                                   siblings.erase(key);
                               } else if (ck == ops::ConflictKind::FolderMerge) {
                                   if (act == ops::ConflictAction::MergeAndOverwriteFiles) next_pol = SubPolicy::OverwriteAll;
                                   else if (act == ops::ConflictAction::MergeAndSkipFiles) next_pol = SubPolicy::SkipAll;
                               } else {
                                   allow_ow = true;
                               }
                           }

                           if (src_is_dir) {
                               if (!siblings.contains(norm_key(leaf))) {
                                   remote::RemoteMakeDir(prof, dst_r);
                                   siblings[norm_key(leaf)] = {leaf, dst_r, true, 0, L"", src_ft};
                               }
                               WIN32_FIND_DATAW fd{};
                               HANDLE hf = FindFirstFileW((local_p + L"\\*").c_str(), &fd);
                               if (hf != INVALID_HANDLE_VALUE) {
                                   std::vector<std::wstring> cnames;
                                   do {
                                       if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                                       if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
                                       cnames.emplace_back(fd.cFileName);
                                   } while (FindNextFileW(hf, &fd));
                                   FindClose(hf);
                                   for (const auto& cn : cnames) {
                                       if (!upload_node(core::JoinPath(local_p, cn), dst_r, cn, next_pol, err_out)) {
                                           return false;
                                       }
                                   }
                               }
                               return true;
                           }

                           const auto ur = remote::RemoteUpload(prof, local_p, dst_r, nullptr, allow_ow);
                           if (!ur.ok) {
                               err_out = ur.message;
                               return false;
                           }
                           if (allow_ow) remote::RemoveSavedRemoteFile(prof, dst_r);
                           siblings[norm_key(leaf)] = {leaf, dst_r, false, src_sz, L"", src_ft};
                           return true;
                       };

                   size_t ok_cnt = 0;
                   std::wstring last_err;
                   bool aborted = false;
                   for (const auto& e : session.entries) {
                       const size_t sl = e.staged_path.find_last_of(L"\\/");
                       const std::wstring leaf = (sl != std::wstring::npos) ? e.staged_path.substr(sl + 1) : e.staged_path;
                       const size_t sk_before = skipped_cnt;
                       if (upload_node(e.staged_path, base_rdir, leaf, SubPolicy::Prompt, last_err)) {
                           if (skipped_cnt == sk_before) ++ok_cnt;
                       } else {
                           aborted = true;
                           break;
                       }
                   }
                   const bool fully_uploaded = (!aborted && skipped_cnt == 0 && ok_cnt == session.entries.size() && ok_cnt > 0);
                   ops::FinalizeRecycleBinDragSession(
                       session,
                       (fully_uploaded && consume_from_recycle_bin)
                           ? ops::RecycleDragDisposition::MovedUnoptimized
                           : ops::RecycleDragDisposition::Cancelled);
                   remote::RemoveCachedProfileDirs(prof);
                   {
                       std::lock_guard<std::mutex> lock(data_mutex_);
                       if (!aborted) {
                           transfer_result_toast_ = (fully_uploaded && consume_from_recycle_bin
                               ? L"已从回收站还原并上传 "
                               : L"已从回收站上传 ") + std::to_wstring(ok_cnt) + L" 项" +
                               (skipped_cnt > 0 ? (L"（已跳过 " + std::to_wstring(skipped_cnt) + L" 项，源回收站项已保留）") : L"");
                       } else {
                           transfer_result_toast_ = last_err.empty() ? L"从回收站上传到远端已中止" : last_err;
                       }
                   }
                   if (target && IsWindow(target)) PostMessageW(target, kMsgTransferDone, 0, 0);
               });
}

void BlinkWindow::CopySelected(bool is_cut) {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (pane.IsRecycleBin()) {
        auto rb_items = SelectedRecycleBinItemsOfPane(pane, true);
        if (rb_items.empty()) return;
        std::vector<RemoteDragItem> clip_items;
        clip_items.reserve(rb_items.size());
        for (const auto& rb : rb_items) {
            clip_items.push_back({rb.display_name, rb.data_r_path, rb.is_directory, rb.size_bytes});
        }
        const bool ok = SetRemoteClipboardFiles(
            clip_items,
            [](const std::vector<RemoteDragItem>& roots) {
                return ExpandLocalRecycleClipItems(roots);
            },
            [](const RemoteDragItem& item, const std::wstring& temp_file) -> bool {
                return ops::CopyPathRecursiveClean(item.remote_path, temp_file, false);
            },
            is_cut);

        remote_clipboard_.active = false;
        if (ok) {
            recycle_clipboard_.active = true;
            recycle_clipboard_.is_cut = is_cut;
            recycle_clipboard_.items = std::move(rb_items);
            recycle_clipboard_.clipboard_seq = GetClipboardSequenceNumber();
            status_toast_ = (is_cut ? L"已从回收站剪切 " : L"已从回收站复制 ") +
                            std::to_wstring(recycle_clipboard_.items.size()) + L" 项（已保留原文件名）";
        } else {
            recycle_clipboard_.active = false;
            status_toast_ = L"写入系统剪贴板失败，请重试";
        }
        Render();
        return;
    }
    if (IsPaneRemote(pane)) {
        auto items = SelectedRemoteItemsOfPane(pane);
        if (items.empty()) return;
        const auto prof = remotes_[static_cast<size_t>(pane.remote_idx)];
        std::vector<RemoteDragItem> clip_items;
        clip_items.reserve(items.size());
        for (const auto& it : items) {
            clip_items.push_back({it.name, it.remote_path, it.is_directory, it.size_bytes});
        }
        SetRemoteClipboardFiles(
            clip_items,
            [prof](const std::vector<RemoteDragItem>& roots) {
                return ExpandRemoteDragItems(prof, roots);
            },
            [prof](const RemoteDragItem& item, const std::wstring& temp_file) -> bool {
                return remote::RemoteDownload(prof, item.remote_path, temp_file).ok;
            },
            is_cut);

        recycle_clipboard_.active = false;
        remote_clipboard_.active = true;
        remote_clipboard_.is_cut = is_cut;
        remote_clipboard_.remote_idx = pane.remote_idx;
        remote_clipboard_.profile = prof;
        remote_clipboard_.items = std::move(items);
        remote_clipboard_.clipboard_seq = GetClipboardSequenceNumber();
        status_toast_ = (is_cut ? L"已剪切 " : L"已复制 ") +
                        std::to_wstring(remote_clipboard_.items.size()) + L" 个远端项";
        Render();
        return;
    }
    remote_clipboard_.active = false;
    recycle_clipboard_.active = false;
    const auto paths = SelectedPathsOfActivePane();
    if (paths.empty()) return;
    ClearRemoteClipboardIfOwned();
    if (ops::SetClipboardFiles(hwnd_, paths, is_cut)) {
        status_toast_ = (is_cut ? L"已剪切 " : L"已复制 ") + std::to_wstring(paths.size()) + L" 项到剪贴板";
        Render();
    } else {
        status_toast_ = L"写入系统剪贴板失败，请重试";
        Render();
    }
}

void BlinkWindow::PasteIntoActivePane() {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (pane.IsRecycleBin()) {
        status_toast_ = L"回收站视图不支持直接粘贴文件";
        Render();
        return;
    }
    const bool recycle_clip_valid =
        recycle_clipboard_.active &&
        !recycle_clipboard_.items.empty() &&
        (GetClipboardSequenceNumber() == recycle_clipboard_.clipboard_seq);

    if (recycle_clip_valid) {
        auto items = recycle_clipboard_.items;
        const bool is_cut = recycle_clipboard_.is_cut;
        if (IsPaneRemote(pane)) {
            if (is_cut) {
                recycle_clipboard_.active = false;
                ClearRemoteClipboardIfOwned();
            }
            StartRecycleToRemoteTransfer(std::move(items), pane.remote_idx, pane.remote_dir, is_cut);
            return;
        }
        if (!pane.current_path.empty() && !pane.is_search_view) {
            if (is_cut) {
                recycle_clipboard_.active = false;
                ClearRemoteClipboardIfOwned();
            }
            StartRecycleToLocalTransfer(std::move(items), pane.current_path, is_cut);
            return;
        }
        return;
    }
    recycle_clipboard_.active = false;

    const bool remote_clip_valid =
        remote_clipboard_.active &&
        !remote_clipboard_.items.empty() &&
        (GetClipboardSequenceNumber() == remote_clipboard_.clipboard_seq);

    if (remote_clip_valid) {
        auto items = remote_clipboard_.items;
        const auto src_prof = remote_clipboard_.profile;
        const bool is_cut = remote_clipboard_.is_cut;
        if (IsPaneRemote(pane)) {
            if (is_cut) remote_clipboard_.active = false;
            StartRemoteToRemoteTransfer(src_prof, std::move(items),
                                        remotes_[static_cast<size_t>(pane.remote_idx)],
                                        pane.remote_dir, is_cut);
            return;
        }
        if (!pane.current_path.empty() && !pane.is_search_view) {
            if (is_cut) remote_clipboard_.active = false;
            StartRemoteToLocalTransfer(src_prof, std::move(items), pane.current_path, is_cut);
            return;
        }
        return;
    }

    remote_clipboard_.active = false;
    const auto payload = ops::ReadClipboardFiles(hwnd_);
    if (payload.paths.empty()) {
        if (PasteClipboardDirectToActivePane(0)) {
            return;
        }
        status_toast_ = L"剪贴板中没有可粘贴的文件、截图或文本";
        Render();
        return;
    }

    if (IsPaneRemote(pane)) {
        UploadLocalFilesToRemote(payload.paths, pane.remote_dir, pane.remote_idx, payload.is_cut);
        return;
    }

    if (pane.current_path.empty() || pane.is_search_view) return;
    const bool was_busy = transfer_active_;
    const DWORD clip_seq = GetClipboardSequenceNumber();
    StartAsyncTransfer(payload.paths, pane.current_path, payload.is_cut);
    if (!was_busy && payload.is_cut && GetClipboardSequenceNumber() == clip_seq) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (OpenClipboard(hwnd_)) {
                EmptyClipboard();
                CloseClipboard();
                break;
            }
            Sleep(10);
        }
    }
}

bool BlinkWindow::PasteClipboardDirectToActivePane(int mode) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return false;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[active_p];
    if (pane.IsRecycleBin() || pane.is_search_view) return false;
    if (!IsPaneRemote(pane) && pane.current_path.empty()) return false;

    std::wstring clip_text;
    remote::ClipboardImagePayload clip_img;
    const bool prefer_text = (mode == 2);
    const auto kind = remote::ReadWindowsClipboardForDirectPaste(hwnd_, prefer_text, clip_text, clip_img);

    if (mode == 1 && kind != remote::LocalClipboardKind::Image) {
        status_toast_ = L"剪贴板中当前没有可用的图片或截图";
        Render();
        return true;
    }
    if (mode == 2 && kind != remote::LocalClipboardKind::Text) {
        status_toast_ = L"剪贴板中当前没有可用的文本内容";
        Render();
        return true;
    }
    if (kind != remote::LocalClipboardKind::Image && kind != remote::LocalClipboardKind::Text) {
        return false;
    }

    const bool is_img = (kind == remote::LocalClipboardKind::Image);
    const std::wstring base_name = is_img
        ? ops::BuildTimestampedClipboardFileName(L"截图", L".png")
        : ops::BuildTimestampedClipboardFileName(L"剪贴板", L".txt");

    if (IsPaneRemote(pane)) {
        const std::wstring chosen_name = ops::ResolveUniqueChildFileName(
            base_name,
            [&](const std::wstring& cand) {
                const std::wstring cl = core::ToLowerFast(cand);
                for (const auto& e : pane.entries) {
                    if (e.name_lower == cl) return true;
                }
                return false;
            });
        std::string upload_bytes;
        if (is_img) {
            upload_bytes = std::move(clip_img.encoded_bytes);
        } else {
            upload_bytes = WideToUtf8(clip_text);
        }
        const int ridx = pane.remote_idx;
        const auto prof = remotes_[static_cast<size_t>(ridx)];
        const std::wstring base_rdir = remote::NormalizeRemotePath(pane.remote_dir);
        const std::wstring dst_rpath = (base_rdir == L"/") ? (L"/" + chosen_name) : (base_rdir + L"/" + chosen_name);
        const uint64_t byte_len = upload_bytes.size();

        status_toast_ = L"正在上传剪贴板" + std::wstring(is_img ? L"截图：" : L"文本：") + chosen_name + L"…";
        Render();

        HWND target = hwnd_;
        pool_.Post(core::TaskLane::HeavyIo,
                   [this, target, ridx, prof, base_rdir, dst_rpath, base_name, chosen_name, byte_len, is_img,
                    payload = std::move(upload_bytes)]() {
                       std::wstring final_name = chosen_name;
                       std::wstring final_rpath = dst_rpath;
                       auto r = remote::RemoteUploadBytes(prof, payload.data(), payload.size(), final_rpath, false);
                       if (!r.ok && !r.auth_failed && !r.disconnected) {
                           for (int retry = 2; retry <= 20 && !r.ok; ++retry) {
                               const size_t dot = base_name.find_last_of(L'.');
                               final_name = (dot != std::wstring::npos && dot > 0)
                                   ? (base_name.substr(0, dot) + L" (" + std::to_wstring(retry) + L")" + base_name.substr(dot))
                                   : (base_name + L" (" + std::to_wstring(retry) + L")");
                               final_rpath = (base_rdir == L"/") ? (L"/" + final_name) : (base_rdir + L"/" + final_name);
                               r = remote::RemoteUploadBytes(prof, payload.data(), payload.size(), final_rpath, false);
                           }
                       }
                       if (r.ok) {
                           RemotePaneMutation mut;
                           mut.kind = RemoteMutationKind::AddFile;
                           mut.remote_idx = ridx;
                           mut.remote_dir = base_rdir;
                           mut.new_path = final_rpath;
                           mut.new_name = final_name;
                           mut.new_size_bytes = byte_len;
                           mut.highlight_new_item = true;
                           mut.toast = std::wstring(is_img ? L"已将剪贴板截图上传为 " : L"已将剪贴板文本上传为 ") +
                                       final_name + L" (" + core::FormatFileSize(byte_len) + L")";
                           {
                               std::lock_guard<std::mutex> lk(data_mutex_);
                               remote_mutation_queue_.push(std::move(mut));
                           }
                           if (target && IsWindow(target)) PostMessageW(target, kMsgRemoteMutated, 0, 0);
                           return;
                       }
                       if (r.auth_failed) RequestRemoteAuthPrompt(ridx, active_tab_, -1, base_rdir, r.message);
                       {
                           std::lock_guard<std::mutex> lk(data_mutex_);
                           transfer_result_toast_ = r.message.empty() ? L"上传剪贴板文件失败" : r.message;
                       }
                       if (target && IsWindow(target)) PostMessageW(target, kMsgTransferDone, 2, 0);
                   });
        return true;
    }

    ops::OpResult wres;
    if (is_img) {
        wres = ops::WriteBinaryFileToDirectory(
            pane.current_path, base_name, clip_img.encoded_bytes.data(), clip_img.encoded_bytes.size());
    } else {
        wres = ops::WriteUtf8TextFileToDirectory(pane.current_path, base_name, clip_text);
    }

    if (!wres.ok) {
        status_toast_ = wres.message.empty() ? L"保存剪贴板文件失败" : wres.message;
        Render();
        return true;
    }

    folder_size_cache_.InvalidatePathAndAncestors(pane.current_path);
    ops::UndoRecord urec;
    urec.kind = ops::UndoKind::NewFile;
    urec.after_path = wres.created_or_target_path;
    urec.allow_large_snapshot = true;
    undo_mgr_.Push(std::move(urec));

    std::wstring pdir, pleaf;
    core::SplitRevealTarget(wres.created_or_target_path, pdir, pleaf);
    if (is_img && clip_img.width > 0 && clip_img.height > 0) {
        status_toast_ = L"已将剪贴板截图保存为 " + pleaf + L" (" +
                        std::to_wstring(clip_img.width) + L"×" + std::to_wstring(clip_img.height) + L")";
    } else {
        status_toast_ = L"已将剪贴板文本保存为 " + pleaf + L"（Ctrl+Z 可撤销）";
    }
    if (!pleaf.empty()) {
        RevealTargetsInPane(active_tab_, active_p, pane.current_path, {pleaf}, false);
    } else {
        RefreshActivePane();
    }
    return true;
}

std::wstring BlinkWindow::ScopeKeyForPane(const FilePane& pane) const {
    if (IsPaneRemote(pane)) {
        const auto& prof = remotes_[static_cast<size_t>(pane.remote_idx)];
        return core::MakeRemoteViewScopeKey(remote::RemotePeerKey(prof), pane.remote_dir);
    }
    if (pane.IsRecycleBin()) {
        return L"special:recycle_bin";
    }
    if (!pane.current_path.empty() && !pane.is_search_view) {
        return core::MakeLocalViewScopeKey(pane.current_path);
    }
    return {};
}

void BlinkWindow::PersistPaneViewPrefs(const FilePane& pane, core::ViewApplyScope scope) {
    const core::FolderViewPrefs fp{
        pane.view_mode,
        pane.sort_field,
        pane.sort_asc,
        pane.group_by
    };
    const std::wstring skey = ScopeKeyForPane(pane);
    core::ApplyFolderViewPrefs(settings_, skey, fp, scope);
    core::SaveSettings(settings_);
}

void BlinkWindow::ApplySortFieldToActivePane(core::SortField field) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[active_p];
    pane.ToggleSort(field);
    if (field == core::SortField::Size && settings_.show_folder_sizes &&
        !pane.IsRemote() && !pane.IsRecycleBin() && !pane.is_search_view && !pane.current_path.empty()) {
        SchedulePaneFolderSizes(active_tab_, active_p);
    }
    PersistPaneViewPrefs(pane, core::ViewApplyScope::CurrentOnly);
    status_toast_ = std::wstring(L"已按「") + core::SortFieldLabel(pane.sort_field, pane.IsRecycleBin()) +
                    (pane.sort_asc ? L"」递增排序" : L"」递减排序");
    Render();
}

void BlinkWindow::ApplySortDirectionToActivePane(bool ascending) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    pane.SetSort(pane.sort_field, ascending);
    PersistPaneViewPrefs(pane, core::ViewApplyScope::CurrentOnly);
    status_toast_ = std::wstring(L"已切换为") + (ascending ? L"递增（升序 ▲）：" : L"递减（降序 ▼）：") +
                    core::SortFieldLabel(pane.sort_field, pane.IsRecycleBin());
    Render();
}

void BlinkWindow::ApplyViewScopeToActivePane(core::ViewApplyScope scope) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    PersistPaneViewPrefs(pane, scope);
    if (scope == core::ViewApplyScope::CurrentAndSubfolders) {
        status_toast_ = L"已将当前视图、排序与分组套用到本目录及所有子文件夹";
    } else if (scope == core::ViewApplyScope::GlobalDefault) {
        status_toast_ = L"已将当前视图、排序与分组设为全局默认";
    }
    Render();
}

void BlinkWindow::ResetViewOverrideForActivePane() {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    const std::wstring skey = ScopeKeyForPane(pane);
    if (skey.empty()) return;
    core::ResetFolderViewOverride(settings_, skey);
    core::SaveSettings(settings_);
    const auto vprefs = core::ResolveFolderViewPrefs(settings_, skey, pane.IsRecycleBin());
    pane.view_mode = vprefs.view_mode;
    pane.sort_field = vprefs.sort_field;
    pane.sort_asc = vprefs.sort_asc;
    pane.group_by = vprefs.group_by;
    pane.collapsed_groups.clear();
    pane.ResortPreservingSelection();
    status_toast_ = L"已恢复当前目录为默认视图与排序设置";
    Render();
}

void BlinkWindow::ApplyGroupByModeToActivePane(core::GroupByMode mode) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    pane.SetGroupBy(mode);
    PersistPaneViewPrefs(pane, core::ViewApplyScope::CurrentOnly);
    status_toast_ = (mode == core::GroupByMode::None)
        ? L"已关闭文件分组"
        : (std::wstring(L"已按「") + core::GroupByModeLabel(mode) + L"」分组");
    Render();
}

void BlinkWindow::StartAsyncTransfer(std::vector<std::wstring> sources, std::wstring dest_dir, bool is_move) {
    if (sources.empty() || dest_dir.empty()) return;
    if (transfer_active_) {
        status_toast_ = L"当前已有文件传输任务正在进行，请稍候…";
        Render();
        return;
    }

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false);
    transfer_done_bytes_.store(0);
    transfer_total_bytes_.store(0);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    folder_size_cache_.InvalidatePathAndAncestors(dest_dir);
    if (is_move && !sources.empty()) {
        folder_size_cache_.InvalidatePathAndAncestors(core::ParentDirectoryPath(sources[0]));
    }
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        pending_sidebar_refresh_local_ = dest_dir;
    }
    transfer_label_ = (is_move ? L"正在移动 " : L"正在复制 ") +
                      std::to_wstring(sources.size()) + L" 项…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::BackgroundUi,
               [this, target, sources = std::move(sources), dest_dir = std::move(dest_dir), is_move]() {
                   const auto stats = ops::CopyOrMovePathsWithConflictResolver(
                       sources,
                       dest_dir,
                       is_move,
                       [this](const ops::TransferConflictInfo& info) {
                           return PromptTransferConflictFromWorker(info);
                       },
                       [this](uint64_t done, uint64_t total) -> bool {
                           transfer_done_bytes_.store(done, std::memory_order_relaxed);
                           if (total > 0) transfer_total_bytes_.store(total, std::memory_order_relaxed);
                           return !transfer_cancel_.load(std::memory_order_relaxed);
                       });

                   std::wstring toast;
                   if (stats.ok) {
                       if (is_move && !stats.completed_top_moves.empty()) {
                           ops::UndoRecord urec;
                           urec.kind = ops::UndoKind::Move;
                           if (stats.completed_top_moves.size() == 1) {
                               urec.before_path = stats.completed_top_moves[0].first;
                               urec.after_path = stats.completed_top_moves[0].second;
                           } else {
                               urec.batch_moves = stats.completed_top_moves;
                           }
                           std::lock_guard<std::mutex> lock(data_mutex_);
                           undo_mgr_.Push(std::move(urec));
                       }
                       if (stats.transferred_items == 0 && stats.skipped_items > 0) {
                           toast = L"已跳过全部冲突项（共 " + std::to_wstring(stats.skipped_items) + L" 项）";
                       } else {
                           toast = (is_move ? L"移动完成 (" : L"复制完成 (") +
                                   std::to_wstring(stats.transferred_items) + L" 项" +
                                   (stats.skipped_items > 0
                                       ? (L"，已跳过 " + std::to_wstring(stats.skipped_items) + L" 项)")
                                       : L")");
                       }
                   } else if (stats.cancelled) {
                       toast = is_move ? L"文件移动已取消" : L"文件复制已取消";
                   } else {
                       toast = stats.message.empty() ? L"文件传输失败" : stats.message;
                   }
                   {
                       std::lock_guard<std::mutex> lock(data_mutex_);
                       transfer_result_toast_ = std::move(toast);
                   }
                   PostMessageW(target, kMsgTransferDone, 0, 0);
               });
}

void BlinkWindow::DeleteSelected(bool permanent) {
    if (IsActivePaneRemote()) {
        DeleteSelectedRemoteItem();
        return;
    }
    if (tabs_[static_cast<size_t>(active_tab_)].Active().IsRecycleBin()) {
        PurgeSelectedRecycleBinItems();
        return;
    }
    const auto paths = SelectedPathsOfActivePane();
    if (paths.empty()) return;

    ops::OpResult res;
    if (permanent) {
        const std::wstring prompt = L"确定要永久删除这 " + std::to_wstring(paths.size()) +
                                    L" 个项目吗？\n\n此操作不可恢复（不会进入回收站）。";
        if (MessageBoxW(hwnd_, prompt.c_str(), L"Blink - 确认永久删除",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        res = ops::DeletePathsPermanently(hwnd_, paths, true);
    } else {
        std::vector<ops::RecycledItemRecord> recycled;
        res = ops::DeletePathsToRecycleBin(hwnd_, paths, &recycled);
        if (res.ok && !recycled.empty()) {
            ops::UndoRecord urec;
            urec.kind = ops::UndoKind::RecycleDelete;
            urec.recycled_items = std::move(recycled);
            undo_mgr_.Push(std::move(urec));
        }
    }
    if (res.ok) {
        folder_size_cache_.InvalidatePathAndAncestors(tabs_[static_cast<size_t>(active_tab_)].Active().current_path);
        for (const auto& sp : paths) {
            folder_size_cache_.InvalidatePathAndAncestors(core::ParentDirectoryPath(sp));
        }
    }
    status_toast_ = res.ok
        ? (permanent ? L"已永久删除选中项" : L"已移入回收站（Ctrl+Z 可撤销）")
        : res.message;
    RefreshAllLocalAndRecyclePanes();
}

void BlinkWindow::BeginInlineRenameForCreatedLocalPath(const std::wstring& created_full_path, bool is_dir) {
    if (created_full_path.empty() || active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    if (edit_mode_ != EditOverlayMode::None) {
        CommitEditOverlay(IsAutoCommitOnBlurMode(edit_mode_));
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[active_p];

    const size_t sep = created_full_path.find_last_of(L"\\/");
    const std::wstring leaf = (sep != std::wstring::npos && sep + 1 < created_full_path.size())
        ? created_full_path.substr(sep + 1)
        : created_full_path;
    if (leaf.empty()) return;

    core::FileEntry entry;
    entry.name = leaf;
    entry.name_lower = core::ToLowerFast(leaf);
    entry.is_directory = is_dir;
    if (!is_dir) {
        const size_t dot = entry.name_lower.find_last_of(L'.');
        if (dot != std::wstring::npos && dot > 0 && dot + 1 < entry.name_lower.size()) {
            entry.extension = entry.name_lower.substr(dot + 1);
        }
    }
    entry.category = core::ClassifyExtension(entry.extension, is_dir);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(created_full_path.c_str(), GetFileExInfoStandard, &fad)) {
        entry.attributes = fad.dwFileAttributes;
        entry.is_hidden = (fad.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        entry.is_reparse = (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        entry.size_bytes = is_dir ? 0 : ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
        entry.modified_ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
        entry.created_ft = (static_cast<uint64_t>(fad.ftCreationTime.dwHighDateTime) << 32) | fad.ftCreationTime.dwLowDateTime;
    } else {
        FILETIME nft{};
        GetSystemTimeAsFileTime(&nft);
        entry.modified_ft = (static_cast<uint64_t>(nft.dwHighDateTime) << 32) | nft.dwLowDateTime;
        entry.created_ft = entry.modified_ft;
    }

    pane.ClearLocatedHighlight();
    const int target_vi = pane.UpsertLocalEntryAndFocus(std::move(entry));
    if (target_vi < 0) {
        RefreshActivePane();
        return;
    }
    RefreshPreviewForSelection();
    rename_target_path_ = created_full_path;
    rename_target_remote_idx_ = -1;
    rename_target_is_dir_ = is_dir;
    rename_target_old_name_ = leaf;
    rename_is_fresh_local_create_ = true;
    inline_edit_tab_ = active_tab_;
    inline_edit_pane_ = active_p;
    inline_edit_vis_row_ = target_vi;
    BeginEditOverlay(EditOverlayMode::RenameBox);
}

void BlinkWindow::BeginRemoteInlineCreate(EditOverlayMode mode) {
    if (mode != EditOverlayMode::RemoteNewFolderBox && mode != EditOverlayMode::RemoteNewTextFileBox) return;
    if (edit_mode_ != EditOverlayMode::None) {
        CommitEditOverlay(IsAutoCommitOnBlurMode(edit_mode_));
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[active_p];
    if (!IsPaneRemote(pane) || pane.is_loading) return;

    const bool is_folder = (mode == EditOverlayMode::RemoteNewFolderBox);
    std::wstring default_name;
    pane.ClearLocatedHighlight();
    const int draft_vi = pane.InsertRemoteInlineDraft(is_folder, default_name);
    if (draft_vi < 0) return;

    rename_target_path_.clear();
    rename_target_remote_idx_ = pane.remote_idx;
    rename_target_is_dir_ = is_folder;
    rename_target_old_name_ = default_name;
    rename_is_fresh_local_create_ = false;
    inline_edit_tab_ = active_tab_;
    inline_edit_pane_ = active_p;
    inline_edit_vis_row_ = draft_vi;
    BeginEditOverlay(mode);
}

void BlinkWindow::CreateNewFolderInActivePane() {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (IsPaneRemote(pane)) {
        BeginRemoteInlineCreate(EditOverlayMode::RemoteNewFolderBox);
        return;
    }
    if (pane.current_path.empty() || pane.is_search_view || pane.IsRecycleBin()) return;
    const auto res = ops::CreateNewFolder(pane.current_path);
    if (res.ok) {
        undo_mgr_.Push({ops::UndoKind::NewFolder, L"", res.created_or_target_path});
        status_toast_ = L"已新建文件夹，可直接输入名称";
        RefreshExpandedSidebarNodesForLocalDir(pane.current_path);
        BeginInlineRenameForCreatedLocalPath(res.created_or_target_path, true);
    } else {
        status_toast_ = res.message;
        Render();
    }
}

void BlinkWindow::CreateNewTextFileInActivePane() {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (IsPaneRemote(pane)) {
        BeginRemoteInlineCreate(EditOverlayMode::RemoteNewTextFileBox);
        return;
    }
    if (pane.current_path.empty() || pane.is_search_view || pane.IsRecycleBin()) return;
    const auto res = ops::CreateNewTextFile(pane.current_path);
    status_toast_ = res.ok ? L"已新建文本文档，可直接输入名称" : res.message;
    if (res.ok) {
        undo_mgr_.Push({ops::UndoKind::NewFile, L"", res.created_or_target_path});
        BeginInlineRenameForCreatedLocalPath(res.created_or_target_path, false);
    } else {
        Render();
    }
}

void BlinkWindow::CreateFileFromTemplateInActivePane(uint32_t tpl_idx) {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (IsPaneRemote(pane)) {
        if (tpl_idx == 0) BeginRemoteInlineCreate(EditOverlayMode::RemoteNewTextFileBox);
        return;
    }
    if (pane.current_path.empty() || pane.is_search_view || pane.IsRecycleBin()) return;
    const auto& tpls = ops::GetCachedShellNewTemplates();
    if (tpl_idx >= tpls.size()) return;
    const auto res = ops::CreateFileFromShellNew(pane.current_path, tpls[tpl_idx]);
    status_toast_ = res.message;
    if (res.ok) {
        undo_mgr_.Push({ops::UndoKind::NewFile, L"", res.created_or_target_path});
        BeginInlineRenameForCreatedLocalPath(res.created_or_target_path, false);
    } else {
        Render();
    }
}

void BlinkWindow::CompressSelectedToZipAsync() {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (IsPaneRemote(pane)) {
        status_toast_ = L"远端存储暂不支持直接在远端打包 ZIP，请先下载到本地目录后再压缩";
        Render();
        return;
    }
    if (pane.IsRecycleBin()) {
        status_toast_ = L"回收站项目请先还原后再打包为 ZIP";
        Render();
        return;
    }
    auto sources = SelectedPathsOfActivePane();
    if (sources.empty()) return;
    if (transfer_active_) {
        status_toast_ = L"当前已有后台文件任务正在进行，请稍候…";
        Render();
        return;
    }

    const std::wstring dest_zip = ops::SuggestZipOutputPath(sources);
    if (dest_zip.empty()) {
        status_toast_ = L"无法确定目标 ZIP 输出路径";
        Render();
        return;
    }

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false);
    transfer_done_bytes_.store(0);
    transfer_total_bytes_.store(0);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    const size_t sl = dest_zip.find_last_of(L'\\');
    const std::wstring zip_leaf = (sl != std::wstring::npos) ? dest_zip.substr(sl + 1) : dest_zip;
    transfer_label_ = L"正在打包为 " + zip_leaf + L"…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::BackgroundUi,
               [this, target, sources = std::move(sources), dest_zip]() {
                   const auto res = ops::CreateZipArchive(sources, dest_zip);
                   {
                       std::lock_guard<std::mutex> lock(data_mutex_);
                       transfer_result_toast_ = res.message;
                       if (res.ok) {
                           pending_reveal_after_transfer_ = res.created_or_target_path;
                       }
                   }
                   PostMessageW(target, kMsgTransferDone, 0, 0);
               });
}

void BlinkWindow::RestoreSelectedRecycleBinItems(bool restore_all) {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (!pane.IsRecycleBin()) return;

    std::vector<ops::RecycleBinItem> targets;
    if (restore_all) {
        targets = pane.recycle_items;
    } else {
        for (size_t i = 0; i < pane.selected.size() && i < pane.visible_indices.size(); ++i) {
            if (pane.selected[i]) {
                const uint32_t raw_i = pane.visible_indices[i];
                if (raw_i < pane.recycle_items.size()) {
                    targets.push_back(pane.recycle_items[raw_i]);
                }
            }
        }
        if (targets.empty() && pane.focused_row >= 0 &&
            pane.focused_row < static_cast<int>(pane.visible_indices.size())) {
            const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(pane.focused_row)];
            if (raw_i < pane.recycle_items.size()) {
                targets.push_back(pane.recycle_items[raw_i]);
            }
        }
    }
    if (targets.empty()) return;

    std::vector<std::wstring> restored_paths;
    const auto res = ops::RestoreRecycleBinItems(targets, &restored_paths);
    if (res.ok && !restored_paths.empty()) {
        for (const auto& rp : restored_paths) {
            folder_size_cache_.InvalidatePathAndAncestors(core::ParentDirectoryPath(rp));
        }
        ops::UndoRecord urec;
        urec.kind = ops::UndoKind::RecycleRestore;
        urec.restored_paths = std::move(restored_paths);
        undo_mgr_.Push(std::move(urec));
    }
    status_toast_ = res.message;
    RefreshAllLocalAndRecyclePanes();
}

void BlinkWindow::OpenSelectedRecycleBinOrigDir() {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (!pane.IsRecycleBin() || pane.focused_row < 0 ||
        pane.focused_row >= static_cast<int>(pane.visible_indices.size())) {
        return;
    }
    const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(pane.focused_row)];
    if (raw_i >= pane.recycle_items.size()) return;
    const std::wstring orig_parent = pane.recycle_items[raw_i].original_parent;
    if (orig_parent.empty()) return;
    if (GetFileAttributesW(orig_parent.c_str()) == INVALID_FILE_ATTRIBUTES) {
        status_toast_ = L"原所在文件夹当前已不存在（还原项目时将自动重建）";
        Render();
        return;
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    NavigatePane(active_tab_, ws.split_mode ? ws.active_pane : 0, orig_parent, true);
}

void BlinkWindow::PurgeSelectedRecycleBinItems() {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (!pane.IsRecycleBin()) return;

    std::vector<ops::RecycleBinItem> targets;
    for (size_t i = 0; i < pane.selected.size() && i < pane.visible_indices.size(); ++i) {
        if (pane.selected[i]) {
            const uint32_t raw_i = pane.visible_indices[i];
            if (raw_i < pane.recycle_items.size()) {
                targets.push_back(pane.recycle_items[raw_i]);
            }
        }
    }
    if (targets.empty() && pane.focused_row >= 0 &&
        pane.focused_row < static_cast<int>(pane.visible_indices.size())) {
        const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(pane.focused_row)];
        if (raw_i < pane.recycle_items.size()) {
            targets.push_back(pane.recycle_items[raw_i]);
        }
    }
    if (targets.empty()) return;

    const std::wstring prompt = L"确定要从回收站彻底删除这 " + std::to_wstring(targets.size()) +
                                L" 个项目吗？\n\n彻底删除后将无法再恢复。";
    if (MessageBoxW(hwnd_, prompt.c_str(), L"Blink — 确认彻底删除",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    const auto res = ops::PurgeRecycleBinItems(targets);
    status_toast_ = res.message;
    RefreshAllLocalAndRecyclePanes();
}

void BlinkWindow::EmptyRecycleBinInteractive() {
    const auto all_items = ops::EnumerateSystemRecycleBin();
    if (all_items.empty()) {
        status_toast_ = L"回收站当前已经是空的";
        Render();
        return;
    }
    uint64_t total_bytes = 0;
    for (const auto& it : all_items) total_bytes += it.size_bytes;
    const std::wstring prompt = L"确定要清空回收站中的全部 " + std::to_wstring(all_items.size()) +
                                L" 个项目（共 " + core::FormatFileSize(total_bytes) +
                                L"）吗？\n\n清空后将无法恢复。";
    if (MessageBoxW(hwnd_, prompt.c_str(), L"Blink — 清空回收站",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    const auto res = ops::EmptySystemRecycleBin(hwnd_);
    status_toast_ = res.message;
    RefreshAllLocalAndRecyclePanes();
}

void BlinkWindow::CopySelectedPathText() {
    const auto& active_pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    std::wstring text;
    bool from_recycle = false;
    if (active_pane.IsRecycleBin()) {
        from_recycle = true;
        const auto rb_sel = SelectedRecycleBinItemsOfPane(active_pane, true);
        for (size_t i = 0; i < rb_sel.size(); ++i) {
            if (i > 0) text += L"\r\n";
            text += rb_sel[i].original_path;
        }
        if (text.empty()) text = L"回收站";
    } else if (IsPaneRemote(active_pane)) {
        const auto& prof = remotes_[static_cast<size_t>(active_pane.remote_idx)];
        const auto paths = SelectedPathsOfActivePane();
        if (!paths.empty()) {
            for (size_t i = 0; i < paths.size(); ++i) {
                if (i > 0) text += L"\r\n";
                text += remote::FormatRemoteLocationUri(prof, paths[i]);
            }
        } else {
            text = remote::FormatRemoteLocationUri(prof, active_pane.remote_dir);
        }
    } else {
        const auto paths = SelectedPathsOfActivePane();
        if (!paths.empty()) {
            for (size_t i = 0; i < paths.size(); ++i) {
                if (i > 0) text += L"\r\n";
                text += paths[i];
            }
        } else {
            text = active_pane.current_path;
        }
    }
    if (text.empty()) return;

    if (OpenClipboard(hwnd_)) {
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (h) {
            if (void* ptr = GlobalLock(h)) {
                std::memcpy(ptr, text.c_str(), bytes);
                GlobalUnlock(h);
                if (!SetClipboardData(CF_UNICODETEXT, h)) {
                    GlobalFree(h);
                }
            } else {
                GlobalFree(h);
            }
        }
        CloseClipboard();
        status_toast_ = from_recycle ? L"已复制文件原路径" : L"已复制文件路径";
        Render();
    }
}

void BlinkWindow::OpenTerminalInActivePane() {
    OpenTerminalInActivePane(L"wt");
}

void BlinkWindow::ExecuteContextAction(CtxAction action, uint32_t shell_cmd_id) {
    StaticShellVerb chosen_static_verb;
    const bool was_for_items = ctx_menu_.for_items;
    const bool was_sidebar_pinned = ctx_menu_.sidebar_target_is_pinned;
    const int saved_target_param = ctx_menu_.target_pane;
    const uint64_t active_menu_gen = ctx_menu_.menu_gen;
    const auto saved_place_toggles = ctx_menu_.sidebar_place_toggles;
    if (action == CtxAction::StaticShellVerb && shell_cmd_id < ctx_menu_.static_verbs.size()) {
        chosen_static_verb = ctx_menu_.static_verbs[shell_cmd_id];
    }
    ctx_menu_.Close();
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[active_p];

    switch (action) {
        case CtxAction::Open:
            if (pane.focused_row >= 0) ActivateVisibleItem(active_p, pane.focused_row, false);
            break;
        case CtxAction::RunAsAdmin:
            if (pane.focused_row >= 0) ActivateVisibleItem(active_p, pane.focused_row, true);
            break;
        case CtxAction::OpenFileLocation:
            if (pane.focused_row >= 0) {
                const std::wstring target = pane.FullPathAtVisible(pane.focused_row);
                if (!target.empty()) RevealTargetInBlink(target);
            }
            break;
        case CtxAction::OpenInNewTab:
            if (pane.focused_row >= 0 && tabs_.size() < 10) {
                const std::wstring full = pane.FullPathAtVisible(pane.focused_row);
                const bool from_remote = IsPaneRemote(pane);
                const int from_ridx = pane.remote_idx;
                TabWorkspace nw;
                nw.panes[0].view_mode = settings_.default_view;
                nw.panes[1].view_mode = settings_.default_view;
                nw.panes[0].group_by = settings_.group_by;
                nw.panes[1].group_by = settings_.group_by;
                tabs_.push_back(std::move(nw));
                active_tab_ = static_cast<int>(tabs_.size()) - 1;
                if (from_remote) {
                    BrowseRemoteProfileInPane(active_tab_, 0, from_ridx, full);
                } else {
                    NavigatePane(active_tab_, 0, full, true);
                }
                KickAnimation();
            }
            break;
        case CtxAction::OpenInNewWindow:
            if (pane.focused_row >= 0) {
                StartupOptions copts;
                if (IsPaneRemote(pane)) {
                    copts.initial_remote_idx = pane.remote_idx;
                    copts.initial_remote_dir = pane.FullPathAtVisible(pane.focused_row);
                } else {
                    copts.initial_path = pane.FullPathAtVisible(pane.focused_row);
                }
                SpawnInProcessWindowWithOptions(std::move(copts));
            }
            break;
        case CtxAction::TabNew:
            if (tabs_.size() < 10) {
                TabWorkspace nw;
                nw.panes[0].view_mode = settings_.default_view;
                nw.panes[1].view_mode = settings_.default_view;
                nw.panes[0].group_by = settings_.group_by;
                nw.panes[1].group_by = settings_.group_by;
                tabs_.push_back(std::move(nw));
                active_tab_ = static_cast<int>(tabs_.size()) - 1;
                SyncPaneWatchers();
                KickAnimation();
                Render();
            }
            break;
        case CtxAction::TabDuplicate:
            DuplicateTabAt(ctx_tab_idx_ >= 0 ? ctx_tab_idx_ : active_tab_);
            break;
        case CtxAction::TabMoveToNewWindow: {
            const int tidx = (ctx_tab_idx_ >= 0 && ctx_tab_idx_ < static_cast<int>(tabs_.size()))
                ? ctx_tab_idx_ : active_tab_;
            POINT pt{};
            GetCursorPos(&pt);
            if (tabs_.size() > 1) {
                DetachTabToNewWindow(tidx, pt, false);
            } else {
                DuplicateTabAt(tidx);
                DetachTabToNewWindow(static_cast<int>(tabs_.size()) - 1, pt, false);
            }
            break;
        }
        case CtxAction::TabClose:
            CloseTabAt(ctx_tab_idx_ >= 0 ? ctx_tab_idx_ : active_tab_, true);
            break;
        case CtxAction::TabCloseOthers: {
            const int keep = (ctx_tab_idx_ >= 0 && ctx_tab_idx_ < static_cast<int>(tabs_.size()))
                ? ctx_tab_idx_ : active_tab_;
            for (int i = static_cast<int>(tabs_.size()) - 1; i >= 0; --i) {
                if (i != keep) CloseTabAt(i, true);
            }
            break;
        }
        case CtxAction::TabCloseRight: {
            const int anchor = (ctx_tab_idx_ >= 0 && ctx_tab_idx_ < static_cast<int>(tabs_.size()))
                ? ctx_tab_idx_ : active_tab_;
            for (int i = static_cast<int>(tabs_.size()) - 1; i > anchor; --i) {
                CloseTabAt(i, true);
            }
            break;
        }
        case CtxAction::TabReopenClosed:
            ReopenLastClosedTab();
            break;
        case CtxAction::QuickPreview:
            show_preview_pane_ = true;
            preview_anim_.target = 1.0f;
            RefreshPreviewForSelection();
            KickAnimation();
            Render();
            break;
        case CtxAction::Cut: CopySelected(true); break;
        case CtxAction::Copy: CopySelected(false); break;
        case CtxAction::Paste: PasteIntoActivePane(); break;
        case CtxAction::PasteClipboardImage: PasteClipboardDirectToActivePane(1); break;
        case CtxAction::PasteClipboardText: PasteClipboardDirectToActivePane(2); break;
        case CtxAction::Rename: BeginRenameSelected(); break;
        case CtxAction::DeleteRecycle: DeleteSelected(false); break;
        case CtxAction::DeletePermanent: DeleteSelected(true); break;
        case CtxAction::CopyPath: CopySelectedPathText(); break;
        case CtxAction::ExtractArchive:
            RefreshPreviewForSelection();
            if (preview_data_.kind != PreviewKind::Archive && pane.focused_row >= 0) {
                if (const auto* e = pane.EntryAtVisible(pane.focused_row)) {
                    preview_data_ = BuildPreviewData(host_.Context(), pane.FullPathAtVisible(pane.focused_row), *e);
                }
            }
            ExtractSelectedArchive();
            break;
        case CtxAction::CompressToZip: CompressSelectedToZipAsync(); break;
        case CtxAction::NewFolder: CreateNewFolderInActivePane(); break;
        case CtxAction::NewTextFile: CreateNewTextFileInActivePane(); break;
        case CtxAction::NewFromTemplate: CreateFileFromTemplateInActivePane(shell_cmd_id); break;
        case CtxAction::RecycleRestore: RestoreSelectedRecycleBinItems(false); break;
        case CtxAction::RecycleRestoreAll: RestoreSelectedRecycleBinItems(true); break;
        case CtxAction::RecycleOpenOrigDir: OpenSelectedRecycleBinOrigDir(); break;
        case CtxAction::RecycleDeletePerm: PurgeSelectedRecycleBinItems(); break;
        case CtxAction::RecycleEmptyBin: EmptyRecycleBinInteractive(); break;
        case CtxAction::Refresh: RefreshActivePane(); break;
        case CtxAction::Undo: UndoLastOp(); break;
        case CtxAction::ToggleView:
            pane.view_mode = static_cast<core::ViewMode>((static_cast<int>(pane.view_mode) + 1) % 3);
            PersistPaneViewPrefs(pane, core::ViewApplyScope::CurrentOnly);
            Render();
            break;
        case CtxAction::ToggleSplit:
            SetSplitPaneEnabled(!ws.split_mode);
            break;
        case CtxAction::OpenTerminal: OpenTerminalInActivePane(); break;
        case CtxAction::Properties:
            OpenPropertiesForActiveSelection();
            break;
        case CtxAction::ShareItem: {
            if (IsPaneRemote(pane)) {
                status_toast_ = L"远端存储项目无法直接开启本机局域网共享，请先下载到本地目录";
                Render();
                break;
            }
            auto paths = SelectedPathsOfActivePane();
            const std::wstring target = !paths.empty() ? paths[0] : pane.current_path;
            if (!target.empty()) {
                const DWORD attr = GetFileAttributesW(target.c_str());
                const bool is_dir = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
                if (is_dir) OpenShareManager(target);
                else OpenBlinkPropertiesForPath(target);
            }
            break;
        }
        case CtxAction::DriveOpen:
        case CtxAction::DriveShare:
        case CtxAction::DriveFormat:
        case CtxAction::DriveEject:
        case CtxAction::DriveProperties: {
            std::wstring root;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                const int didx = ctx_menu_.target_pane;
                if (didx >= 0 && didx < static_cast<int>(drives_.size())) {
                    root = drives_[static_cast<size_t>(didx)].root;
                }
            }
            if (!root.empty()) {
                if (action == CtxAction::DriveOpen) {
                    NavigatePane(active_tab_, active_p, root, true);
                } else if (action == CtxAction::DriveShare) {
                    OpenShareManager(root);
                } else if (action == CtxAction::DriveFormat) {
                    const wchar_t dl = static_cast<wchar_t>(towupper(root[0]));
                    if (dl >= L'A' && dl <= L'Z') {
                        ReleaseDriveHandles(dl);
                        const UINT drv_num = static_cast<UINT>(dl - L'A');
                        SHFormatDrive(hwnd_, drv_num, SHFMT_ID_DEFAULT, 0);
                        QueryDrivesAsync();
                    }
                } else if (action == CtxAction::DriveEject) {
                    const wchar_t dl = static_cast<wchar_t>(towupper(root[0]));
                    if (dl >= L'A' && dl <= L'Z') {
                        ReleaseDriveHandles(dl);
                        const std::wstring vol_path = std::wstring(L"\\\\.\\") + dl + L":";
                        HANDLE hv = CreateFileW(vol_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                        bool ok = false;
                        if (hv != INVALID_HANDLE_VALUE) {
                            DWORD br = 0;
                            DeviceIoControl(hv, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
                            DeviceIoControl(hv, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &br, nullptr);
                            PREVENT_MEDIA_REMOVAL pmr{};
                            pmr.PreventMediaRemoval = FALSE;
                            DeviceIoControl(hv, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &br, nullptr);
                            ok = DeviceIoControl(hv, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &br, nullptr) != FALSE;
                            CloseHandle(hv);
                        }
                        status_toast_ = ok
                            ? (std::wstring(L"已安全弹出 ") + dl + L":")
                            : (std::wstring(L"无法弹出 ") + dl + L":（可能有其他程序正在使用该磁盘）");
                        QueryDrivesAsync();
                        Render();
                    }
                } else {
                    OpenBlinkPropertiesForPath(root);
                }
            }
            break;
        }
        case CtxAction::SystemMoreOptions: {
            POINT pt{};
            GetCursorPos(&pt);
            auto paths = SelectedPathsOfActivePane();
            if (!paths.empty()) {
                LaunchShellHost(paths, false, pt, false);
            } else if (!pane.current_path.empty()) {
                LaunchShellHost({pane.current_path}, false, pt, true);
            }
            break;
        }
        case CtxAction::StaticShellVerb: {
            if (!chosen_static_verb.command_template.empty()) {
                auto paths = was_for_items ? SelectedPathsOfActivePane() : std::vector<std::wstring>{};
                const std::wstring target = !paths.empty() ? paths[0] : pane.current_path;
                if (!target.empty()) {
                    ExecuteStaticShellVerb(chosen_static_verb, target, !was_for_items);
                }
            }
            break;
        }
        case CtxAction::ShellExtCommand: {
            if (shell_cmd_id != 0) {
                POINT pt{};
                GetCursorPos(&pt);
                shell_menu_bridge_.InvokeAsync(active_menu_gen, shell_cmd_id, pt);
            }
            break;
        }
        case CtxAction::AddRemoteConnection:
            AddRemoteConnection();
            break;
        case CtxAction::RemotePinFavorite: {
            const int ridx = saved_target_param;
            if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
                const auto& prof = remotes_[static_cast<size_t>(ridx)];
                const std::wstring pin = EncodeRemotePin(prof.name, prof.remote_root);
                const std::wstring pl = core::ToLowerFast(pin);
                bool exists = false;
                for (const auto& pf : settings_.pinned_folders) {
                    if (core::ToLowerFast(pf) == pl) { exists = true; break; }
                }
                if (!exists && settings_.pinned_folders.size() < 16) {
                    settings_.pinned_folders.push_back(pin);
                    core::SaveSettings(settings_);
                    status_toast_ = L"已将网络位置固定到快速访问：" + prof.name;
                } else if (exists) {
                    status_toast_ = L"该网络位置已在快速访问收藏中";
                }
                Render();
            }
            break;
        }
        case CtxAction::SidebarTogglePlace: {
            if (shell_cmd_id < saved_place_toggles.size()) {
                const std::wstring& pname = saved_place_toggles[shell_cmd_id].first;
                const bool cur_hidden = core::IsSidebarPlaceHidden(settings_, pname);
                core::SetSidebarPlaceHidden(settings_, pname, !cur_hidden);
                core::SaveSettings(settings_);
                status_toast_ = cur_hidden ? (L"已恢复左侧栏快捷入口：" + pname)
                                           : (L"已隐藏左侧栏快捷入口：" + pname);
                Render();
            }
            break;
        }
        case CtxAction::SidebarPinCurrent:
            PinActiveLocationToFavorites();
            break;
        case CtxAction::SidebarOpenTarget:
        case CtxAction::SidebarOpenTargetNewTab: {
            int dst_tab = active_tab_;
            int dst_pane = active_p;
            if (action == CtxAction::SidebarOpenTargetNewTab && tabs_.size() < 10) {
                TabWorkspace nw;
                nw.panes[0].view_mode = settings_.default_view;
                nw.panes[1].view_mode = settings_.default_view;
                nw.panes[0].group_by = settings_.group_by;
                nw.panes[1].group_by = settings_.group_by;
                tabs_.push_back(std::move(nw));
                active_tab_ = static_cast<int>(tabs_.size()) - 1;
                dst_tab = active_tab_;
                dst_pane = 0;
            }
            if (was_sidebar_pinned) {
                OpenPinnedFavorite(saved_target_param, dst_tab, dst_pane);
            } else {
                std::wstring target;
                {
                    std::lock_guard<std::mutex> lock(data_mutex_);
                    if (saved_target_param >= 0 && saved_target_param < static_cast<int>(places_.size())) {
                        target = places_[static_cast<size_t>(saved_target_param)].path;
                    }
                }
                NavigatePane(dst_tab, dst_pane, target, true);
            }
            KickAnimation();
            break;
        }
        case CtxAction::SidebarPinTarget: {
            std::wstring target;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (saved_target_param >= 0 && saved_target_param < static_cast<int>(places_.size())) {
                    target = places_[static_cast<size_t>(saved_target_param)].path;
                }
            }
            if (!target.empty()) {
                const std::wstring cl = core::ToLowerFast(target);
                bool exists = false;
                for (const auto& pf : settings_.pinned_folders) {
                    if (core::ToLowerFast(pf) == cl) { exists = true; break; }
                }
                if (!exists && settings_.pinned_folders.size() < 16) {
                    settings_.pinned_folders.push_back(target);
                    core::SaveSettings(settings_);
                    status_toast_ = L"已添加到固定收藏";
                } else if (exists) {
                    status_toast_ = L"该目录已在固定收藏中";
                }
                Render();
            }
            break;
        }
        case CtxAction::SidebarHideTargetPlace: {
            std::wstring pname;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (saved_target_param > 0 && saved_target_param < static_cast<int>(places_.size())) {
                    pname = places_[static_cast<size_t>(saved_target_param)].name;
                }
            }
            if (!pname.empty()) {
                core::SetSidebarPlaceHidden(settings_, pname, true);
                core::SaveSettings(settings_);
                status_toast_ = L"已隐藏快捷入口（右键「快捷入口」或设置中心可随时恢复）：" + pname;
                Render();
            }
            break;
        }
        case CtxAction::SidebarRemovePinned: {
            if (saved_target_param >= 0 && saved_target_param < static_cast<int>(settings_.pinned_folders.size())) {
                settings_.pinned_folders.erase(settings_.pinned_folders.begin() + saved_target_param);
                core::SaveSettings(settings_);
                status_toast_ = L"已从固定收藏移除";
                Render();
            }
            break;
        }
        case CtxAction::RemoteConnect: {
            const int ridx = ctx_menu_.target_pane;
            if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
                BrowseRemoteProfile(ridx, remotes_[static_cast<size_t>(ridx)].remote_root);
            }
            break;
        }
        case CtxAction::RemoteOpenMountedDrive: {
            const int ridx = ctx_menu_.target_pane;
            if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
                const std::wstring drv = remote::GetMountedRemoteDriveLetter(remotes_[static_cast<size_t>(ridx)].name);
                if (!drv.empty()) {
                    NavigatePane(active_tab_, active_p, drv + L"\\", true);
                }
            }
            break;
        }
        case CtxAction::RemoteToggleMount:
            ToggleMountRemoteProfile(ctx_menu_.target_pane);
            break;
        case CtxAction::RemoteEdit: {
            const int ridx = ctx_menu_.target_pane;
            if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
                const auto old_prof = remotes_[static_cast<size_t>(ridx)];
                auto edited = old_prof;
                if (ShowAddRemoteConnectionDialog(hwnd_, edited, true, settings_.theme, palette_)) {
                    if (old_prof.endpoint != edited.endpoint || old_prof.username != edited.username) {
                        remote::DeleteRemoteCredential(remote::CredentialKeyForProfile(old_prof));
                    }
                    remote::MigrateWatchedRemoteEditsProfile(old_prof, edited, ridx);
                    remotes_[static_cast<size_t>(ridx)] = edited;
                    remote::SaveRemoteProfiles(remotes_);
                    remote::TriggerImmediateRemoteEditSync();
                    status_toast_ = L"已更新远端连接：" + edited.name;
                    BrowseRemoteProfile(ridx, edited.remote_root);
                } else {
                    Render();
                }
            }
            break;
        }
        case CtxAction::RemoteDelete: {
            const int ridx = ctx_menu_.target_pane;
            if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
                const auto prof = remotes_[static_cast<size_t>(ridx)];
                remote::ClearWatchedRemoteEditsForProfile(prof);
                remote::UnmountRemoteDrive(prof.name);
                if (settings_.auto_mount_remotes.erase(prof.name) > 0) {
                    core::SaveSettings(settings_);
                }
                remote::DeleteRemoteCredential(remote::CredentialKeyForProfile(prof));
                remotes_.erase(remotes_.begin() + ridx);
                ClearRemoteProfileReferences(ridx);
                remote::SaveRemoteProfiles(remotes_);
                status_toast_ = L"已删除远端连接：" + prof.name;
                Render();
            }
            break;
        }
        case CtxAction::RemoteUploadFiles:
            PickAndUploadRemoteFiles();
            break;
        case CtxAction::RemoteDownloadTo:
            DownloadSelectedRemoteItemTo();
            break;
        case CtxAction::RemoteNewFolder:
            CreateNewFolderInActivePane();
            break;
        case CtxAction::RemoteDeleteItem:
            DeleteSelectedRemoteItem();
            break;
        case CtxAction::ViewDetails:
        case CtxAction::ViewGrid:
        case CtxAction::ViewCompact:
        case CtxAction::ViewPhotoWall: {
            const auto mode = (action == CtxAction::ViewDetails)   ? core::ViewMode::Details
                            : (action == CtxAction::ViewGrid)      ? core::ViewMode::Grid
                            : (action == CtxAction::ViewPhotoWall) ? core::ViewMode::PhotoWall
                                                                   : core::ViewMode::Compact;
            auto& ap = tabs_[static_cast<size_t>(active_tab_)].Active();
            ap.view_mode = mode;
            PersistPaneViewPrefs(ap, core::ViewApplyScope::CurrentOnly);
            Render();
            break;
        }
        case CtxAction::SortByName:          ApplySortFieldToActivePane(core::SortField::Name); break;
        case CtxAction::SortByModified:      ApplySortFieldToActivePane(core::SortField::Modified); break;
        case CtxAction::SortBySize:          ApplySortFieldToActivePane(core::SortField::Size); break;
        case CtxAction::SortByType:          ApplySortFieldToActivePane(core::SortField::Type); break;
        case CtxAction::SortAscending:       ApplySortDirectionToActivePane(true); break;
        case CtxAction::SortDescending:      ApplySortDirectionToActivePane(false); break;
        case CtxAction::ViewScopeSubtree:    ApplyViewScopeToActivePane(core::ViewApplyScope::CurrentAndSubfolders); break;
        case CtxAction::ViewScopeGlobal:     ApplyViewScopeToActivePane(core::ViewApplyScope::GlobalDefault); break;
        case CtxAction::ViewScopeResetCurrent: ResetViewOverrideForActivePane(); break;
        case CtxAction::ToggleDetailColumn: {
            if (shell_cmd_id < 6u) {
                settings_.detail_columns_mask ^= (1u << shell_cmd_id);
                core::SaveSettings(settings_);
                Render();
            }
            break;
        }
        case CtxAction::GroupByNone:    ApplyGroupByModeToActivePane(core::GroupByMode::None); break;
        case CtxAction::GroupByDate:    ApplyGroupByModeToActivePane(core::GroupByMode::ModifiedDate); break;
        case CtxAction::GroupByType:    ApplyGroupByModeToActivePane(core::GroupByMode::FileType); break;
        case CtxAction::GroupBySize:    ApplyGroupByModeToActivePane(core::GroupByMode::FileSize); break;
        case CtxAction::GroupByInitial: ApplyGroupByModeToActivePane(core::GroupByMode::NameInitial); break;
        case CtxAction::ExpandAllGroups:
            pane.SetAllGroupsCollapsed(false);
            Render();
            break;
        case CtxAction::CollapseAllGroups:
            pane.SetAllGroupsCollapsed(true);
            Render();
            break;
        case CtxAction::ToggleFolderSizes: {
            settings_.show_folder_sizes = !settings_.show_folder_sizes;
            core::SaveSettings(settings_);
            if (settings_.show_folder_sizes) {
                status_toast_ = L"已开启子文件夹大小自动计算与占比条";
                for (int p = 0; p < (ws.split_mode ? 2 : 1); ++p) {
                    SchedulePaneFolderSizes(active_tab_, p);
                }
            } else {
                CancelAllFolderSizeJobs();
                for (int p = 0; p < 2; ++p) {
                    ws.panes[p].known_sized_folders_lower.clear();
                    for (auto& e : ws.panes[p].entries) {
                        if (e.is_directory) e.size_bytes = 0;
                    }
                    ws.panes[p].RecomputeMaxEntrySize();
                }
                status_toast_ = L"已关闭子文件夹大小自动计算";
            }
            Render();
            break;
        }
        case CtxAction::ToggleHiddenFiles:
            settings_.show_hidden = !settings_.show_hidden;
            core::SaveSettings(settings_);
            sidebar_tree_.InvalidateAllLoadedChildren();
            RefreshAllExpandedSidebarNodes();
            RefreshActivePane();
            break;
        case CtxAction::PrefAppearance:
            show_theme_drawer_ = true;
            drawer_anim_.target = 1.0f;
            KickAnimation();
            Render();
            break;
        case CtxAction::PrefSettingsCenter:
            OpenSettingsCenter();
            break;
        case CtxAction::PrefShareCenter:
            OpenShareManager();
            break;
        case CtxAction::PrefRemoteManager:
            OpenRemoteManager();
            break;
        case CtxAction::PrefRebuildIndex:
            RebuildIndexAsync();
            break;
        case CtxAction::PrefToggleDefaultFm: {
            std::wstring msg;
            SetBlinkDefaultFileManager(!is_default_fm_, !is_default_fm_, &msg);
            is_default_fm_ = IsBlinkDefaultFileManager();
            status_toast_ = msg;
            Render();
            break;
        }
        case CtxAction::PrefToggleCloseTray:
            settings_.close_action = (settings_.close_action == 2) ? 1 : 2;
            core::SaveSettings(settings_);
            status_toast_ = (settings_.close_action == 2)
                ? L"已开启：点击关闭按钮时最小化到系统托盘"
                : L"已切换：点击关闭按钮时直接退出 Blink";
            Render();
            break;
        case CtxAction::SidebarTreeOpen:
        case CtxAction::SidebarTreeOpenNewTab: {
            if (ctx_tree_item_.full_path.empty()) break;
            int dst_tab = active_tab_;
            int dst_pane = active_p;
            if (action == CtxAction::SidebarTreeOpenNewTab && tabs_.size() < 10) {
                TabWorkspace nw;
                nw.panes[0].view_mode = settings_.default_view;
                nw.panes[1].view_mode = settings_.default_view;
                nw.panes[0].group_by = settings_.group_by;
                nw.panes[1].group_by = settings_.group_by;
                tabs_.push_back(std::move(nw));
                active_tab_ = static_cast<int>(tabs_.size()) - 1;
                dst_tab = active_tab_;
                dst_pane = 0;
            }
            if (ctx_tree_item_.remote_idx >= 0 &&
                ctx_tree_item_.remote_idx < static_cast<int>(remotes_.size())) {
                BrowseRemoteProfileInPane(dst_tab, dst_pane, ctx_tree_item_.remote_idx, ctx_tree_item_.full_path, true);
            } else {
                NavigatePane(dst_tab, dst_pane, ctx_tree_item_.full_path, true);
            }
            SyncPaneWatchers();
            KickAnimation();
            break;
        }
        case CtxAction::SidebarTreeOpenNewWindow: {
            if (ctx_tree_item_.full_path.empty()) break;
            StartupOptions copts;
            if (ctx_tree_item_.remote_idx >= 0 &&
                ctx_tree_item_.remote_idx < static_cast<int>(remotes_.size())) {
                copts.initial_remote_idx = ctx_tree_item_.remote_idx;
                copts.initial_remote_dir = ctx_tree_item_.full_path;
            } else {
                copts.initial_path = ctx_tree_item_.full_path;
            }
            SpawnInProcessWindowWithOptions(std::move(copts));
            break;
        }
        case CtxAction::SidebarTreeToggleExpand: {
            if (!ctx_tree_item_.node_key.empty() && !ctx_tree_item_.full_path.empty()) {
                ToggleSidebarTreeTarget({ctx_tree_item_.scope_id, ctx_tree_item_.node_key,
                                         ctx_tree_item_.full_path, ctx_tree_item_.remote_idx}, false);
            }
            break;
        }
        case CtxAction::SidebarTreePin: {
            if (ctx_tree_item_.full_path.empty()) break;
            std::wstring pin_val;
            if (ctx_tree_item_.remote_idx >= 0 &&
                ctx_tree_item_.remote_idx < static_cast<int>(remotes_.size())) {
                pin_val = EncodeRemotePin(remotes_[static_cast<size_t>(ctx_tree_item_.remote_idx)].name,
                                          remote::NormalizeRemotePath(ctx_tree_item_.full_path));
            } else {
                pin_val = core::NormalizeDirectoryPath(ctx_tree_item_.full_path);
            }
            const std::wstring pl = core::ToLowerFast(pin_val);
            bool exists = false;
            for (const auto& pf : settings_.pinned_folders) {
                if (core::ToLowerFast(pf) == pl) { exists = true; break; }
            }
            if (!exists && settings_.pinned_folders.size() < 16) {
                settings_.pinned_folders.push_back(pin_val);
                core::SaveSettings(settings_);
                status_toast_ = L"已添加到固定收藏：" + ctx_tree_item_.name;
            } else if (exists) {
                status_toast_ = L"该目录已在固定收藏中";
            }
            Render();
            break;
        }
        case CtxAction::SidebarTreeTerminal: {
            if (ctx_tree_item_.remote_idx >= 0 &&
                ctx_tree_item_.remote_idx < static_cast<int>(remotes_.size())) {
                OpenSshTerminalForRemoteProfile(
                    remotes_[static_cast<size_t>(ctx_tree_item_.remote_idx)],
                    ctx_tree_item_.full_path);
            } else if (!ctx_tree_item_.full_path.empty()) {
                const std::wstring dir = ctx_tree_item_.full_path;
                const std::wstring args = L"-d \"" + dir + L"\"";
                if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", L"wt.exe", args.c_str(),
                                                            dir.c_str(), SW_SHOWNORMAL)) <= 32) {
                    ShellExecuteW(hwnd_, L"open", L"powershell.exe", nullptr, dir.c_str(), SW_SHOWNORMAL);
                }
            }
            break;
        }
        case CtxAction::SidebarTreeShare:
            if (ctx_tree_item_.remote_idx < 0 && !ctx_tree_item_.full_path.empty()) {
                OpenShareManager(ctx_tree_item_.full_path);
            }
            break;
        case CtxAction::SidebarTreeProperties:
            if (ctx_tree_item_.remote_idx >= 0 &&
                ctx_tree_item_.remote_idx < static_cast<int>(remotes_.size()) &&
                !ctx_tree_item_.full_path.empty()) {
                const auto& prof = remotes_[static_cast<size_t>(ctx_tree_item_.remote_idx)];
                std::vector<RemoteItemPropsSpec> specs{{
                    ctx_tree_item_.name,
                    remote::NormalizeRemotePath(ctx_tree_item_.full_path),
                    true,
                    0,
                    0
                }};
                ShowBlinkRemotePropertiesDialog(hwnd_, prof, specs, settings_.theme, palette_);
            } else if (ctx_tree_item_.remote_idx < 0 && !ctx_tree_item_.full_path.empty()) {
                OpenBlinkPropertiesForPath(ctx_tree_item_.full_path);
            }
            break;
        case CtxAction::PrefExitApp:
            CloseAllBlinkInstances();
            break;
        default:
            Render();
            break;
    }
}

void BlinkWindow::BeginRenameSelected() {
    if (edit_mode_ != EditOverlayMode::None) {
        CommitEditOverlay(IsAutoCommitOnBlurMode(edit_mode_));
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[active_p];
    if (pane.IsRecycleBin()) return;
    if (IsPaneRemote(pane)) {
        const auto sel_remote = SelectedRemoteItemsOfPane(pane);
        if (sel_remote.size() >= 2) {
            std::vector<ops::BatchRenameInputItem> batch_in;
            batch_in.reserve(sel_remote.size());
            for (const auto& ri : sel_remote) {
                batch_in.push_back({ri.name, ri.remote_path, ri.is_directory});
            }
            std::vector<std::wstring> sibs;
            sibs.reserve(pane.entries.size());
            for (const auto& pe : pane.entries) {
                sibs.push_back(pe.name);
            }
            std::wstring msg;
            const auto prof = remotes_[static_cast<size_t>(pane.remote_idx)];
            if (ShowRemoteBatchRenameDialog(hwnd_, prof, batch_in, sibs, &msg)) {
                status_toast_ = msg;
                RefreshExpandedSidebarNodesForRemoteDir(pane.remote_idx, pane.remote_dir);
                BrowseRemoteProfileInPane(active_tab_, active_p, pane.remote_idx, pane.remote_dir, false);
            } else if (!msg.empty()) {
                status_toast_ = msg;
                Render();
            }
            return;
        }
        if (pane.focused_row < 0) return;
        const auto* e = pane.EntryAtVisible(pane.focused_row);
        if (!e) return;
        rename_target_path_ = pane.FullPathAtVisible(pane.focused_row);
        rename_target_remote_idx_ = pane.remote_idx;
        rename_target_is_dir_ = e->is_directory;
        rename_target_old_name_ = e->name;
        rename_is_fresh_local_create_ = false;
        if (rename_target_path_.empty() || rename_target_path_ == FilePane::kRemoteInlineDraftPath) return;
        inline_edit_tab_ = active_tab_;
        inline_edit_pane_ = active_p;
        inline_edit_vis_row_ = pane.focused_row;
        BeginEditOverlay(EditOverlayMode::RenameBox);
        return;
    }
    rename_target_remote_idx_ = -1;
    const auto selected_paths = SelectedPathsOfActivePane();
    if (selected_paths.size() >= 2) {
        std::wstring msg;
        if (ShowBatchRenameDialog(hwnd_, selected_paths, undo_mgr_, &msg)) {
            status_toast_ = msg;
            RefreshActivePane();
        } else if (!msg.empty()) {
            status_toast_ = msg;
            Render();
        }
        return;
    }
    if (pane.focused_row < 0) return;
    const auto* e = pane.EntryAtVisible(pane.focused_row);
    if (!e) return;
    rename_target_path_ = pane.FullPathAtVisible(pane.focused_row);
    rename_target_is_dir_ = e->is_directory;
    rename_target_old_name_ = e->name;
    rename_is_fresh_local_create_ = false;
    if (rename_target_path_.empty()) return;
    inline_edit_tab_ = active_tab_;
    inline_edit_pane_ = active_p;
    inline_edit_vis_row_ = pane.focused_row;
    BeginEditOverlay(EditOverlayMode::RenameBox);
}

void BlinkWindow::CommitRenameText(const std::wstring& raw_new_name) {
    const std::wstring target_path = rename_target_path_;
    const std::wstring old_name = rename_target_old_name_;
    const int target_ridx = rename_target_remote_idx_;
    const bool target_is_dir = rename_target_is_dir_;
    const bool fresh_local_create = rename_is_fresh_local_create_;

    rename_target_path_.clear();
    rename_target_old_name_.clear();
    rename_target_remote_idx_ = -1;
    rename_target_is_dir_ = false;
    rename_is_fresh_local_create_ = false;

    if (target_path.empty() || raw_new_name.empty() || raw_new_name == old_name) {
        return;
    }

    std::wstring new_name = raw_new_name;
    if (!target_is_dir && !old_name.empty()) {
        const auto ext_chk = core::EvaluateRenameExtensionChange(old_name, new_name, false);
        if (ext_chk.action == core::RenameExtensionAction::MissingOriginalExt) {
            const std::wstring prompt =
                L"新文件名“" + new_name + L"”未包含原扩展名“" + ext_chk.old_ext +
                L"”，直接移除可能导致文件无法正常打开。\n\n"
                L"• 点击【是(Y)】自动补全为“" + ext_chk.rescued_name + L"”（推荐）\n"
                L"• 点击【否(N)】仍移除扩展名\n"
                L"• 点击【取消】放弃本次重命名";
            const int ans = MessageBoxW(hwnd_, prompt.c_str(), L"保留原文件扩展名？",
                                        MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
            if (ans == IDCANCEL || ans == 0) {
                Render();
                return;
            }
            if (ans == IDYES) {
                new_name = ext_chk.rescued_name;
                if (new_name == old_name) {
                    Render();
                    return;
                }
            }
        } else if (ext_chk.action == core::RenameExtensionAction::ChangedExt) {
            const std::wstring prompt =
                L"如果更改文件扩展名（" + ext_chk.old_ext + L" → " + ext_chk.new_ext +
                L"），可能会导致文件不可用或无法直接打开。\n\n确定要更改扩展名吗？";
            const int ans = MessageBoxW(hwnd_, prompt.c_str(), L"确认更改扩展名",
                                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON1);
            if (ans != IDYES) {
                Render();
                return;
            }
        }
    }

    if (target_ridx >= 0 && target_ridx < static_cast<int>(remotes_.size())) {
        const int ridx = target_ridx;
        const std::wstring src_path = remote::NormalizeRemotePath(target_path);
        if (new_name.find_first_of(L"\\/") != std::wstring::npos ||
            new_name == L"." || new_name == L"..") {
            status_toast_ = L"远端名称无效（不能为 . / .. 或包含斜杠）";
            Render();
            return;
        }
        const size_t slash = src_path.find_last_of(L'/');
        const std::wstring parent = (slash == std::wstring::npos || slash == 0) ? L"/" : src_path.substr(0, slash);
        const std::wstring dst_path = (parent == L"/") ? (L"/" + new_name) : (parent + L"/" + new_name);
        if (dst_path == src_path) return;
        const auto prof = remotes_[static_cast<size_t>(ridx)];
        if (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
            const auto& ap = tabs_[static_cast<size_t>(active_tab_)].Active();
            if (ap.remote_idx == ridx && remote::NormalizeRemotePath(ap.remote_dir) == parent) {
                const bool case_sens = (prof.protocol == remote::RemoteProtocol::Sftp);
                const std::wstring nk = case_sens ? new_name : core::ToLowerFast(new_name);
                const std::wstring ok = case_sens ? old_name : core::ToLowerFast(old_name);
                if (nk != ok) {
                    for (const auto& pe : ap.entries) {
                        const std::wstring ek = case_sens ? pe.name : pe.name_lower;
                        if (ek == nk) {
                            status_toast_ = L"当前远端目录已存在同名项目：" + new_name;
                            Render();
                            return;
                        }
                    }
                }
            }
        }
        HWND target = hwnd_;
        pool_.Post(core::TaskLane::HeavyIo, [this, target, ridx, parent, prof, src_path, dst_path, new_name]() {
            const auto r = remote::RemoteMove(prof, src_path, dst_path, false);
            if (r.ok) {
                remote::RemoveCachedRemoteDir(prof, src_path);
                remote::RenameSavedRemoteFile(prof, src_path, dst_path);
                RemotePaneMutation mut;
                mut.kind = RemoteMutationKind::RenamePath;
                mut.remote_idx = ridx;
                mut.remote_dir = parent;
                mut.old_path = src_path;
                mut.new_path = dst_path;
                mut.new_name = new_name;
                mut.toast = L"已重命名为 " + new_name;
                {
                    std::lock_guard<std::mutex> lock(data_mutex_);
                    remote_mutation_queue_.push(std::move(mut));
                }
                PostMessageW(target, kMsgRemoteMutated, 0, 0);
                return;
            }
            if (r.auth_failed) {
                RequestRemoteAuthPrompt(ridx, active_tab_, -1, parent, r.message);
            }
            std::wstring toast = r.message.empty() ? L"远端重命名失败" : r.message;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                transfer_result_toast_ = std::move(toast);
            }
            PostMessageW(target, kMsgTransferDone, 2, 0);
        });
        return;
    }
    const auto res = ops::RenamePath(target_path, new_name);
    if (res.ok) {
        if (!fresh_local_create || !undo_mgr_.CoalesceFreshCreatedRename(target_path, res.created_or_target_path)) {
            undo_mgr_.Push({ops::UndoKind::Rename, target_path, res.created_or_target_path});
        }
        status_toast_ = L"已重命名为 " + new_name;
        const std::wstring parent_dir = core::ParentDirectoryPath(target_path);
        if (target_is_dir && !parent_dir.empty()) {
            RefreshExpandedSidebarNodesForLocalDir(parent_dir);
        }
        bool updated_in_place = false;
        if (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            for (int p = 0; p < (ws.split_mode ? 2 : 1); ++p) {
                auto& pn = ws.panes[p];
                if (pn.IsRemote() || pn.IsRecycleBin()) continue;
                if (pn.is_search_view ||
                    core::ToLowerFast(core::NormalizeDirectoryPath(pn.current_path)) ==
                        core::ToLowerFast(core::NormalizeDirectoryPath(parent_dir))) {
                    if (pn.ApplyInPlaceLocalRename(target_path, res.created_or_target_path, new_name) >= 0) {
                        updated_in_place = true;
                    }
                }
            }
        }
        if (updated_in_place) {
            RefreshPreviewForSelection();
            Render();
        } else {
            RefreshActivePane();
        }
    } else {
        status_toast_ = res.message;
        Render();
    }
}

void BlinkWindow::UndoLastOp() {
    ops::OpResult res;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        res = undo_mgr_.Undo();
    }
    if (res.ok) {
        if (!res.created_or_target_path.empty()) {
            folder_size_cache_.InvalidatePathAndAncestors(core::ParentDirectoryPath(res.created_or_target_path));
        }
        if (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
            const auto& ap = tabs_[static_cast<size_t>(active_tab_)].Active();
            if (!ap.IsRecycleBin() && !ap.current_path.empty()) {
                folder_size_cache_.InvalidatePathAndAncestors(ap.current_path);
            }
        }
    }
    status_toast_ = !res.message.empty() ? res.message : (res.ok ? L"已撤销上一步操作" : L"撤销失败");
    RefreshAllLocalAndRecyclePanes();
}

void BlinkWindow::RedoLastOp() {
    ops::OpResult res;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        res = undo_mgr_.Redo();
    }
    if (res.ok) {
        if (!res.created_or_target_path.empty()) {
            folder_size_cache_.InvalidatePathAndAncestors(core::ParentDirectoryPath(res.created_or_target_path));
        }
        if (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
            const auto& ap = tabs_[static_cast<size_t>(active_tab_)].Active();
            if (!ap.IsRecycleBin() && !ap.current_path.empty()) {
                folder_size_cache_.InvalidatePathAndAncestors(ap.current_path);
            }
        }
    }
    status_toast_ = !res.message.empty() ? res.message : (res.ok ? L"已重做操作" : L"重做失败");
    RefreshAllLocalAndRecyclePanes();
}

void BlinkWindow::LaunchShellHost(const std::vector<std::wstring>& paths, bool properties, POINT screen_pt, bool bg_mode) {
    if (paths.empty()) return;
    wchar_t self_exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self_exe, MAX_PATH);

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return;
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);

    // Spawn Blink.exe itself in isolated --shell-host sub-mode (zero external BlinkShellHost.exe needed!)
    std::wstring cmd = L"\"" + std::wstring(self_exe) + L"\" --shell-host";
    if (properties) {
        cmd += L" --properties";
    } else {
        cmd += L" --x " + std::to_wstring(screen_pt.x) + L" --y " + std::to_wstring(screen_pt.y);
        if (bg_mode) cmd += L" --bg";
    }

    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = rd;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd);
        std::string payload;
        for (const auto& p : paths) {
            payload += WideToUtf8(p);
            payload.push_back('\n');
        }
        DWORD written = 0;
        WriteFile(wr, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
        CloseHandle(wr);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        CloseHandle(rd);
        CloseHandle(wr);
    }
}

void BlinkWindow::ToggleMountRemoteProfile(int ridx) {
    if (ridx < 0 || ridx >= static_cast<int>(remotes_.size())) return;
    const auto prof = remotes_[static_cast<size_t>(ridx)];
    const std::wstring cur_drv = remote::GetMountedRemoteDriveLetter(prof.name);
    if (!cur_drv.empty()) {
        if (settings_.auto_mount_remotes.erase(prof.name) > 0) {
            core::SaveSettings(settings_);
        }
        status_toast_ = L"正在卸载本地磁盘 " + cur_drv + L"…";
        RefreshRemoteManagerDialogIfOpen(status_toast_);
        Render();
        HWND target = hwnd_;
        pool_.Post(core::TaskLane::BackgroundUi, [this, target, prof, cur_drv]() {
            remote::UnmountRemoteDrive(prof.name);
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                transfer_result_toast_ = L"已卸载本地磁盘 " + cur_drv + L"（" + prof.name + L"）";
            }
            QueryDrivesAsync();
            if (target && IsWindow(target)) PostMessageW(target, kMsgTransferDone, 0, 0);
        });
        return;
    }
    if (!remote::IsWinFspAvailable()) {
        status_toast_ = L"未检测到 WinFsp，请先安装 WinFsp 后再挂载为本地磁盘";
        RefreshRemoteManagerDialogIfOpen(status_toast_);
        Render();
        return;
    }
    status_toast_ = L"正在挂载「" + prof.name + L"」为本地磁盘…";
    RefreshRemoteManagerDialogIfOpen(status_toast_);
    Render();
    HWND target = hwnd_;
    std::wstring pref_drv;
    auto mit = settings_.auto_mount_remotes.find(prof.name);
    if (mit != settings_.auto_mount_remotes.end()) pref_drv = mit->second;
    pool_.Post(core::TaskLane::BackgroundUi, [this, target, prof, pref_drv]() {
        std::wstring drv, err;
        const bool ok = remote::MountRemoteDrive(prof, drv, &err, pref_drv);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            if (ok) {
                settings_.auto_mount_remotes[prof.name] = drv;
                core::SaveSettings(settings_);
            }
            transfer_result_toast_ = ok
                ? (L"已将「" + prof.name + L"」挂载到本地磁盘 " + drv + L"\\")
                : (err.empty() ? L"挂载本地磁盘失败" : err);
        }
        if (ok) QueryDrivesAsync();
        PostMessageW(target, kMsgTransferDone, 2, 0);
    });
}

void BlinkWindow::OpenShareManager(const std::wstring& add_path) {
    OpenModelessShareManagerDialog(
        hwnd_, share_cfg_, settings_.theme, palette_,
        [this](const remote::ShareConfig& updated) {
            share_cfg_ = updated;
            remote::SaveShareConfig(share_cfg_);
            std::wstring err;
            if (remote::StartOrUpdateShareServer(share_cfg_, &err)) {
                status_toast_ = share_cfg_.enabled
                    ? (L"Blink 文件共享已开启（端口 " + std::to_wstring(share_cfg_.port) + L"）")
                    : L"Blink 文件共享已关闭";
            } else {
                status_toast_ = err.empty() ? L"启动共享服务失败" : err;
            }
            SyncClipboardService();
            Render();
        },
        add_path);
}

void BlinkWindow::SyncClipboardService() {
    HWND target = hwnd_;
    std::wstring clip_err;
    if (!remote::StartOrUpdateClipboardSync(
            share_cfg_,
            [this, target](const std::wstring& sender, const std::wstring& text) {
                {
                    std::lock_guard<std::mutex> lock(data_mutex_);
                    pending_remote_clip_sender_ = sender;
                    pending_remote_clip_text_ = text;
                }
                if (target) PostMessageW(target, kMsgRemoteClipboard, 0, 0);
            },
            &clip_err,
            [this, target](const std::wstring& sender, const std::string& mime,
                           uint32_t width, uint32_t height, std::string&& raw_bytes) {
                {
                    std::lock_guard<std::mutex> lock(data_mutex_);
                    pending_remote_clip_img_sender_ = sender;
                    pending_remote_clip_img_mime_ = mime;
                    pending_remote_clip_img_w_ = width;
                    pending_remote_clip_img_h_ = height;
                    pending_remote_clip_img_bytes_ = std::move(raw_bytes);
                }
                if (target) PostMessageW(target, kMsgRemoteClipboardImage, 0, 0);
            })) {
        if (!clip_err.empty()) {
            status_toast_ = L"剪贴板同步启动失败：" + clip_err;
        }
    }
}

void BlinkWindow::HandleDebouncedLocalClipboard() {
    if (!share_cfg_.clipboard_sync_enabled || shutting_down_.load(std::memory_order_relaxed)) return;
    std::wstring txt;
    remote::ClipboardImagePayload img;
    const auto kind = remote::ReadWindowsClipboardForSync(hwnd_, txt, img);
    if (kind == remote::LocalClipboardKind::Text && !txt.empty()) {
        remote::NotifyLocalClipboardText(txt);
    } else if (kind == remote::LocalClipboardKind::Image && !img.encoded_bytes.empty()) {
        remote::NotifyLocalClipboardImage(std::move(img));
    }
}

void BlinkWindow::OpenPropertiesForActiveSelection() {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (pane.IsRecycleBin()) {
        const auto rb_sel = SelectedRecycleBinItemsOfPane(pane, true);
        if (rb_sel.size() == 1) {
            OpenBlinkPropertiesForPath(rb_sel[0].data_r_path,
                                       rb_sel[0].display_name,
                                       L"回收站（原位置：" + rb_sel[0].original_path + L"）");
        } else if (rb_sel.size() > 1) {
            std::vector<std::wstring> r_paths;
            for (const auto& it : rb_sel) r_paths.push_back(it.data_r_path);
            POINT pt{};
            GetCursorPos(&pt);
            LaunchShellHost(r_paths, true, pt);
        }
        return;
    }
    if (IsPaneRemote(pane)) {
        const auto& prof = remotes_[static_cast<size_t>(pane.remote_idx)];
        const auto sel_rem = SelectedRemoteItemsOfPane(pane);
        std::vector<RemoteItemPropsSpec> specs;
        if (!sel_rem.empty()) {
            specs.reserve(sel_rem.size());
            for (const auto& ri : sel_rem) {
                specs.push_back({ri.name, ri.remote_path, ri.is_directory, ri.size_bytes, ri.modified_ft});
            }
        } else {
            const std::wstring rdir = remote::NormalizeRemotePath(pane.remote_dir);
            const size_t sl = rdir.find_last_of(L'/');
            const std::wstring leaf = (rdir == L"/" || sl == std::wstring::npos)
                ? (prof.name.empty() ? L"/" : prof.name)
                : rdir.substr(sl + 1);
            specs.push_back({leaf, rdir, true, 0, 0});
        }
        ShowBlinkRemotePropertiesDialog(hwnd_, prof, specs, settings_.theme, palette_);
        return;
    }
    auto paths = SelectedPathsOfActivePane();
    if (paths.size() > 1) {
        POINT pt{};
        GetCursorPos(&pt);
        LaunchShellHost(paths, true, pt);
    } else {
        const std::wstring target = !paths.empty() ? paths[0] : pane.current_path;
        if (!target.empty()) OpenBlinkPropertiesForPath(target);
    }
}

void BlinkWindow::OpenBlinkPropertiesForPath(const std::wstring& path,
                                              const std::wstring& display_name_override,
                                              const std::wstring& display_location_override) {
    if (path.empty()) return;
    auto open_sys = [this, path]() {
        POINT pt{};
        GetCursorPos(&pt);
        LaunchShellHost({path}, true, pt);
    };
    auto open_mgr = [this]() {
        OpenShareManager();
    };
    if (ShowBlinkPropertiesDialog(hwnd_, path, share_cfg_, settings_.theme, palette_, open_sys, open_mgr,
                                  display_name_override, display_location_override)) {
        remote::SaveShareConfig(share_cfg_);
        std::wstring err;
        if (!remote::StartOrUpdateShareServer(share_cfg_, &err) && !err.empty()) {
            status_toast_ = err;
        } else {
            status_toast_ = L"已更新共享配置";
        }
        Render();
    }
}

bool BlinkWindow::MigrateRemoteProfileToPeer(remote::RemoteProfile& prof, const remote::LanPeerInfo& peer) {
    if (peer.ip.empty()) return false;
    const remote::RemoteProfile old_prof = prof;
    bool changed = false;

    if (!peer.device_id.empty() && prof.device_id != peer.device_id) {
        prof.device_id = peer.device_id;
        changed = true;
    }

    bool target_sftp = (prof.protocol == remote::RemoteProtocol::Sftp);
    if (target_sftp && !peer.sftp_enabled && peer.webdav_enabled) {
        target_sftp = false;
    } else if (!target_sftp && !peer.webdav_enabled && peer.sftp_enabled) {
        target_sftp = true;
    }

    const remote::RemoteProtocol new_proto = target_sftp
        ? remote::RemoteProtocol::Sftp
        : remote::RemoteProtocol::WebDav;
    const uint16_t new_port = target_sftp ? (peer.sftp_port ? peer.sftp_port : 2222) : peer.port;

    std::wstring old_host;
    std::wstring dav_suffix;
    if (prof.protocol == remote::RemoteProtocol::WebDav) {
        const auto ep = remote::ResolveWebDavEndpoint(prof);
        if (ep.ok) {
            old_host = ep.host;
            if (ep.base_path != L"/") dav_suffix = ep.base_path;
        } else {
            old_host = prof.endpoint;
        }
    } else {
        old_host = prof.endpoint;
    }

    const std::wstring new_endpoint = target_sftp
        ? peer.ip
        : (L"http://" + peer.ip + L":" + std::to_wstring(new_port) + dav_suffix);
    const bool new_allow_http = !target_sftp;

    if (prof.protocol != new_proto || prof.endpoint != new_endpoint ||
        prof.port != new_port || prof.allow_http != new_allow_http) {
        const std::wstring old_cred_key = remote::CredentialKeyForProfile(old_prof);
        if (prof.password.empty()) {
            prof.password = remote::LoadRemoteCredential(old_cred_key);
        }
        prof.protocol = new_proto;
        prof.endpoint = new_endpoint;
        prof.port = new_port;
        prof.allow_http = new_allow_http;

        if (!old_host.empty() && prof.name == old_host) {
            prof.name = peer.device_name.empty() ? peer.ip : peer.device_name;
        }

        const std::wstring new_cred_key = remote::CredentialKeyForProfile(prof);
        if (new_cred_key != old_cred_key) {
            if (!prof.password.empty()) {
                remote::SaveRemoteCredential(new_cred_key, prof.username, prof.password);
            }
            remote::DeleteRemoteCredential(old_cred_key);
        }
        changed = true;
    }

    if (changed) {
        remote::MigrateCachedProfileDirs(old_prof, prof);
        remote::MigrateSavedRemotePeer(old_prof, prof);
        if (old_prof.name != prof.name && !old_prof.name.empty() && !prof.name.empty()) {
            for (auto& pin : settings_.pinned_folders) {
                std::wstring pname, rdir;
                if (DecodeRemotePin(pin, pname, rdir) && _wcsicmp(pname.c_str(), old_prof.name.c_str()) == 0) {
                    pin = EncodeRemotePin(prof.name, rdir);
                }
            }
            for (auto& ord : settings_.remote_order) {
                if (_wcsicmp(ord.c_str(), old_prof.name.c_str()) == 0) {
                    ord = prof.name;
                }
            }
            auto mit = settings_.auto_mount_remotes.find(old_prof.name);
            if (mit != settings_.auto_mount_remotes.end()) {
                const std::wstring drv = mit->second;
                settings_.auto_mount_remotes.erase(mit);
                settings_.auto_mount_remotes[prof.name] = drv;
            }
        }
    }
    return changed;
}

void BlinkWindow::ScanLanPeersAsync() {
    if (lan_scanning_) return;
    lan_scanning_ = true;
    status_toast_ = L"正在搜索同一局域网内已开启共享的 Blink 设备…";
    Render();
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::BackgroundUi, [this, target]() {
        auto found = remote::DiscoverLanPeers(1500);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            lan_peers_ = std::move(found);
        }
        PostMessageW(target, kMsgLanPeersReady, 0, 0);
    });
}

void BlinkWindow::ConnectToLanPeer(int peer_idx) {
    remote::LanPeerInfo peer;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        if (peer_idx < 0 || peer_idx >= static_cast<int>(lan_peers_.size())) return;
        peer = lan_peers_[static_cast<size_t>(peer_idx)];
    }
    const bool use_sftp = (!peer.webdav_enabled && peer.sftp_enabled);
    const std::wstring endpoint = use_sftp
        ? peer.ip
        : (L"http://" + peer.ip + L":" + std::to_wstring(peer.port));
    const std::wstring legacy_dav = L"http://" + peer.ip + L":" + std::to_wstring(peer.port) + L"/dav";

    int matched_idx = -1;
    if (!peer.device_id.empty()) {
        for (int i = 0; i < static_cast<int>(remotes_.size()); ++i) {
            if (remotes_[static_cast<size_t>(i)].device_id == peer.device_id) {
                matched_idx = i;
                break;
            }
        }
    }
    if (matched_idx < 0) {
        for (int i = 0; i < static_cast<int>(remotes_.size()); ++i) {
            const auto& existing = remotes_[static_cast<size_t>(i)];
            if (existing.protocol == remote::RemoteProtocol::Sftp && peer.sftp_enabled &&
                existing.endpoint == peer.ip && existing.port == peer.sftp_port) {
                matched_idx = i;
                break;
            }
            if (existing.protocol == remote::RemoteProtocol::WebDav && peer.webdav_enabled &&
                (existing.endpoint == endpoint || existing.endpoint == legacy_dav)) {
                matched_idx = i;
                break;
            }
        }
    }

    if (matched_idx >= 0) {
        auto& existing = remotes_[static_cast<size_t>(matched_idx)];
        const bool migrated = MigrateRemoteProfileToPeer(existing, peer);
        const bool missing_creds = peer.require_auth && existing.password.empty() &&
                                   (existing.protocol != remote::RemoteProtocol::Sftp || existing.key_path.empty());
        if (missing_creds) {
            const auto old_prof = existing;
            auto edited = existing;
            if (!ShowAddRemoteConnectionDialog(hwnd_, edited, true, settings_.theme, palette_, &peer)) {
                if (migrated) remote::SaveRemoteProfiles(remotes_);
                return;
            }
            if (!peer.device_id.empty()) edited.device_id = peer.device_id;
            if (old_prof.endpoint != edited.endpoint || old_prof.username != edited.username) {
                remote::DeleteRemoteCredential(remote::CredentialKeyForProfile(old_prof));
            }
            remote::RemoveCachedProfileDirs(old_prof);
            existing = edited;
            remote::SaveRemoteProfiles(remotes_);
            core::SaveSettings(settings_);
            BrowseRemoteProfile(matched_idx, existing.remote_root.empty() ? L"/" : existing.remote_root);
            return;
        }
        if (migrated) {
            remote::SaveRemoteProfiles(remotes_);
            core::SaveSettings(settings_);
        }
        BrowseRemoteProfile(matched_idx, L"/");
        return;
    }

    remote::RemoteProfile prof;
    prof.name = peer.device_name.empty() ? peer.ip : peer.device_name;
    prof.protocol = use_sftp ? remote::RemoteProtocol::Sftp : remote::RemoteProtocol::WebDav;
    prof.endpoint = endpoint;
    prof.port = use_sftp ? peer.sftp_port : peer.port;
    prof.remote_root = L"/";
    prof.allow_http = !use_sftp;
    prof.username = L"blink";
    prof.device_id = peer.device_id;
    if (peer.require_auth) {
        if (!ShowAddRemoteConnectionDialog(hwnd_, prof, false, settings_.theme, palette_, &peer)) {
            return;
        }
        if (!peer.device_id.empty()) prof.device_id = peer.device_id;
    }
    remotes_.push_back(prof);
    remote::SaveRemoteProfiles(remotes_);
    BrowseRemoteProfile(static_cast<int>(remotes_.size()) - 1, L"/");
}

void BlinkWindow::RefreshPreviewForSelection() {
    if (!show_preview_pane_) return;
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (pane.focused_row < 0) {
        preview_data_ = {};
        return;
    }
    const auto* e = pane.EntryAtVisible(pane.focused_row);
    if (!e) {
        preview_data_ = {};
        return;
    }
    const std::wstring full = pane.FullPathAtVisible(pane.focused_row);
    if (full == preview_data_.full_path && preview_data_.kind != PreviewKind::Empty) return;
    if (IsPaneRemote(pane)) {
        const auto prof = remotes_[static_cast<size_t>(pane.remote_idx)];
        std::wstring saved_local;
        if (!e->is_directory &&
            remote::ResolveVerifiedSavedRemoteFile(prof, full, e->size_bytes, e->modified_ft, saved_local)) {
            preview_data_ = BuildPreviewData(host_.Context(), saved_local, *e);
            preview_data_.full_path = full;
            preview_data_.modified_ft = e->modified_ft;
            return;
        }

        PreviewData meta;
        meta.full_path = full;
        meta.name = e->name;
        meta.extension = e->extension;
        meta.category = e->category;
        meta.is_directory = e->is_directory;
        meta.size_bytes = e->size_bytes;
        meta.modified_ft = e->modified_ft;
        meta.type_label = e->is_directory
            ? L"文件夹"
            : (e->extension.empty() ? L"无后缀文件" : (e->extension + L" 文件"));
        meta.kind = e->is_directory ? PreviewKind::Folder : PreviewKind::Generic;

        const bool want_async_img = (!e->is_directory && e->category == core::FileCategory::Image &&
                                     e->size_bytes <= 50ULL * 1024ULL * 1024ULL);
        const bool want_async_txt = (!e->is_directory &&
                                     (e->category == core::FileCategory::TextCode ||
                                      e->name_lower == L"readme" || e->name_lower == L"license" ||
                                      e->name_lower == L"makefile" || e->name_lower == L".env" ||
                                      e->name_lower == L".gitignore") &&
                                     e->size_bytes <= 256ULL * 1024ULL);
        const uint64_t req_gen = ++preview_req_gen_;
        if (want_async_img || want_async_txt) {
            meta.text_snippet = L"正在后台加载远端快速预览…";
            preview_data_ = std::move(meta);
            const std::wstring fname = e->name;
            const uint64_t fsz = e->size_bytes;
            const uint64_t fmod = e->modified_ft;
            HWND target = hwnd_;
            pool_.Post(core::TaskLane::BackgroundUi, [this, target, req_gen, prof, full, fname, fsz, fmod, want_async_img]() {
                if (want_async_img) {
                    const std::wstring cpath = remote::BuildRemotePreviewCachePath(prof, full, fname, fsz, fmod);
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    bool ready = (GetFileAttributesExW(cpath.c_str(), GetFileExInfoStandard, &fad) &&
                                  (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
                                  (fsz == 0 || (((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow) == fsz)));
                    if (!ready) {
                        ready = remote::RemoteDownload(prof, full, cpath).ok;
                        if (ready) remote::PruneRemotePreviewCache(256ULL * 1024ULL * 1024ULL);
                    }
                    if (ready) {
                        {
                            std::lock_guard<std::mutex> lock(data_mutex_);
                            ready_remote_preview_gen_ = req_gen;
                            ready_remote_preview_kind_ = PreviewKind::Image;
                            ready_remote_preview_full_path_ = full;
                            ready_remote_preview_img_file_ = cpath;
                            ready_remote_preview_text_.clear();
                        }
                        if (target) PostMessageW(target, kMsgRemotePreviewReady, 0, 0);
                    }
                    return;
                }

                std::string raw;
                if (remote::RemoteDownloadToMemory(prof, full, raw, 256ULL * 1024ULL).ok) {
                    if (raw.size() > 16384) raw.resize(16384);
                    std::wstring snippet;
                    if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
                        snippet.assign(reinterpret_cast<const wchar_t*>(raw.data() + 2), (raw.size() - 2) / 2);
                    } else {
                        size_t nul_cnt = 0;
                        for (char c : raw) if (c == '\0') ++nul_cnt;
                        if (nul_cnt > 2) {
                            snippet = L"[二进制文件，不支持文本预览]";
                        } else {
                            size_t off = (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
                                          static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) ? 3 : 0;
                            const int n = MultiByteToWideChar(CP_UTF8, 0, raw.data() + off,
                                                              static_cast<int>(raw.size() - off), nullptr, 0);
                            if (n > 0) {
                                snippet.resize(static_cast<size_t>(n));
                                MultiByteToWideChar(CP_UTF8, 0, raw.data() + off,
                                                    static_cast<int>(raw.size() - off), snippet.data(), n);
                            }
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(data_mutex_);
                        ready_remote_preview_gen_ = req_gen;
                        ready_remote_preview_kind_ = PreviewKind::Text;
                        ready_remote_preview_full_path_ = full;
                        ready_remote_preview_text_ = std::move(snippet);
                        ready_remote_preview_img_file_.clear();
                    }
                    if (target) PostMessageW(target, kMsgRemotePreviewReady, 0, 0);
                }
            });
            return;
        }

        preview_data_ = std::move(meta);
        return;
    }
    if (core::IsPotentiallySlowOrVirtualPath(full) || remote::IsPathOnMountedRemoteDrive(full)) {
        PreviewData meta;
        meta.full_path = full;
        meta.name = e->name;
        meta.extension = e->extension;
        meta.category = e->category;
        meta.is_directory = e->is_directory;
        meta.size_bytes = e->size_bytes;
        meta.modified_ft = e->modified_ft;
        meta.kind = PreviewKind::Generic;
        meta.text_snippet = L"挂载盘文件已跳过同步预读（避免弱网阻塞界面）";
        preview_data_ = std::move(meta);
        return;
    }
    preview_data_ = BuildPreviewData(host_.Context(), full, *e);
}

void BlinkWindow::ExtractSelectedArchive() {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (IsPaneRemote(pane)) {
        status_toast_ = L"远端压缩包请先下载或另存到本地目录后再解压";
        Render();
        return;
    }
    if (preview_data_.kind != PreviewKind::Archive || preview_data_.full_path.empty()) return;
    const std::wstring parent = core::ParentDirectoryPath(preview_data_.full_path);
    if (parent.empty()) return;
    const size_t stem_len = core::ComputeRenameStemLength(preview_data_.name, false);
    std::wstring folder_name = (stem_len > 0 && stem_len < preview_data_.name.size())
        ? preview_data_.name.substr(0, stem_len)
        : (preview_data_.name + L"_extracted");
    std::wstring dest = core::JoinPath(parent, folder_name);
    bool skip_existing = false;

    WIN32_FILE_ATTRIBUTE_DATA dst_fad{};
    if (GetFileAttributesExW(dest.c_str(), GetFileExInfoStandard, &dst_fad)) {
        const bool dst_is_dir = (dst_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring alt_folder = ops::ResolveUniqueChildItemName(
            folder_name, true, [&](const std::wstring& cand) {
                return GetFileAttributesW(core::JoinPath(parent, cand).c_str()) != INVALID_FILE_ATTRIBUTES;
            });
        ops::TransferConflictInfo info;
        info.kind = dst_is_dir ? ops::ConflictKind::FolderMerge : ops::ConflictKind::TypeMismatchDirOverFile;
        info.is_move = false;
        info.item_name = folder_name;
        info.source_display_path = preview_data_.full_path;
        info.dest_display_path = dest;
        info.source_size_bytes = preview_data_.size_bytes;
        info.dest_size_bytes = dst_is_dir
            ? 0ULL
            : ((static_cast<uint64_t>(dst_fad.nFileSizeHigh) << 32) | dst_fad.nFileSizeLow);
        info.source_modified_ft = preview_data_.modified_ft;
        info.dest_modified_ft = (static_cast<uint64_t>(dst_fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                dst_fad.ftLastWriteTime.dwLowDateTime;
        info.suggested_keep_both_name = alt_folder;

        const auto cr = ShowBlinkConflictDialog(hwnd_, info, settings_.theme, palette_);
        if (cr.action == ops::ConflictAction::Cancel || cr.action == ops::ConflictAction::Skip) {
            status_toast_ = L"已取消解压";
            Render();
            return;
        }
        if (cr.action == ops::ConflictAction::KeepBoth) {
            folder_name = alt_folder;
            dest = core::JoinPath(parent, folder_name);
        } else if (cr.action == ops::ConflictAction::MergeAndSkipFiles) {
            skip_existing = true;
        } else if (!dst_is_dir && cr.action == ops::ConflictAction::OverwriteOrMerge) {
            SetFileAttributesW(dest.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileW(dest.c_str())) {
                status_toast_ = L"无法删除目标同名文件：" + folder_name;
                Render();
                return;
            }
        }
    }

    const auto res = ops::ExtractArchiveToDir(preview_data_.full_path, dest, skip_existing);
    status_toast_ = res.ok ? (L"已解压到 " + folder_name) : res.message;
    RefreshActivePane();
}

void BlinkWindow::RenderPreviewPane(ID2D1DeviceContext* dc, const ui::RectF& b) {
    auto br_card = host_.CreateBrush(palette_.card_bg);
    auto br_active = host_.CreateBrush(palette_.card_active);
    auto br_hover = host_.CreateBrush(palette_.card_hover);
    auto br_border = host_.CreateBrush(palette_.border);
    auto br_text = host_.CreateBrush(palette_.text_primary);
    auto br_muted = host_.CreateBrush(palette_.text_secondary);
    auto br_accent = host_.CreateBrush(palette_.accent);

    dc->FillRoundedRectangle(ToRounded(b, 10.0f), br_card.Get());
    dc->DrawRoundedRectangle(ToRounded(b, 10.0f), br_border.Get(), 1.0f);

    auto draw_text = [&](const std::wstring& s, const ui::RectF& r, IDWriteTextFormat* f, ID2D1Brush* br) {
        dc->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), f, ToD2D(r), br,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    if (preview_data_.kind == PreviewKind::Empty) {
        draw_text(L"选中任意文件或文件夹\n按 Space 切换快速预览", b, fmt_center_.Get(), br_muted.Get());
        return;
    }

    float y = b.top + 14.0f;
    const float x = b.left + 14.0f;
    const float cw = b.Width() - 28.0f;

    draw_text(preview_data_.name, {x, y, x + cw, y + 24.0f}, fmt_body_bold_.Get(), br_text.Get());
    y += 28.0f;

    // Preview box
    const float box_h = std::min(220.0f, b.Height() * 0.42f);
    const ui::RectF pbox{x, y, x + cw, y + box_h};
    dc->FillRoundedRectangle(ToRounded(pbox, 8.0f), br_active.Get());
    dc->DrawRoundedRectangle(ToRounded(pbox, 8.0f), br_border.Get(), 1.0f);

    if (preview_data_.kind == PreviewKind::Image && preview_data_.image_bmp) {
        const auto sz = preview_data_.image_bmp->GetSize();
        if (sz.width > 0 && sz.height > 0) {
            const float sc = std::min((pbox.Width() - 12.0f) / sz.width,
                                      (pbox.Height() - 12.0f) / sz.height);
            const float dw = sz.width * sc;
            const float dh = sz.height * sc;
            const float dx = pbox.left + (pbox.Width() - dw) * 0.5f;
            const float dy = pbox.top + (pbox.Height() - dh) * 0.5f;
            dc->DrawBitmap(preview_data_.image_bmp.Get(), D2D1::RectF(dx, dy, dx + dw, dy + dh),
                           1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
    } else if (preview_data_.kind == PreviewKind::CloudOffline &&
               (preview_data_.category == core::FileCategory::Image ||
                preview_data_.category == core::FileCategory::Video) &&
               TryDrawEntryThumbnail(dc, {pbox.left + 8.0f, pbox.top + 8.0f, pbox.right - 8.0f, pbox.bottom - 26.0f},
                                     preview_data_.full_path, preview_data_.name, preview_data_.category,
                                     preview_data_.size_bytes, true, 6.0f, -1, preview_data_.modified_ft)) {
        draw_text(L"☁ 仅保存在云端（已展示云端缩略图，双击按需下载打开）",
                  {pbox.left + 8.0f, pbox.bottom - 22.0f, pbox.right - 8.0f, pbox.bottom - 4.0f},
                  fmt_center_.Get(), br_muted.Get());
    } else if (preview_data_.kind == PreviewKind::Text || preview_data_.kind == PreviewKind::CloudOffline) {
        ui::ComPtr<IDWriteTextFormat> wrap_fmt;
        if (host_.DWrite() && SUCCEEDED(host_.DWrite()->CreateTextFormat(
                L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"zh-CN", &wrap_fmt))) {
            wrap_fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            dc->DrawTextW(preview_data_.text_snippet.c_str(),
                          static_cast<UINT32>(preview_data_.text_snippet.size()),
                          wrap_fmt.Get(),
                          D2D1::RectF(pbox.left + 8.0f, pbox.top + 8.0f, pbox.right - 8.0f, pbox.bottom - 8.0f),
                          br_text.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    } else if (preview_data_.kind == PreviewKind::Archive) {
        float ay = pbox.top + 8.0f;
        for (const auto& item : preview_data_.archive_items) {
            if (ay + 18.0f > pbox.bottom - 6.0f) break;
            draw_text(item, {pbox.left + 8.0f, ay, pbox.right - 8.0f, ay + 18.0f}, fmt_small_.Get(), br_text.Get());
            ay += 18.0f;
        }
    } else {
        const int active_ridx = (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size()))
            ? tabs_[static_cast<size_t>(active_tab_)].Active().remote_idx : -1;
        const ui::RectF thumb_rc{pbox.left + 8.0f, pbox.top + 8.0f, pbox.right - 8.0f, pbox.bottom - 8.0f};
        if (!TryDrawEntryThumbnail(dc, thumb_rc, preview_data_.full_path, preview_data_.name,
                                   preview_data_.category, preview_data_.size_bytes,
                                   preview_data_.is_cloud_offline, 6.0f, active_ridx,
                                   preview_data_.modified_ft)) {
            ui::DrawSystemFileIcon(
                dc,
                {pbox.left + cw * 0.5f - 36.0f, pbox.top + box_h * 0.5f - 36.0f,
                 pbox.left + cw * 0.5f + 36.0f, pbox.top + box_h * 0.5f + 36.0f},
                preview_data_.full_path, preview_data_.extension, preview_data_.category,
                preview_data_.is_directory, preview_data_.is_reparse, preview_data_.is_cloud_offline,
                active_ridx >= 0, palette_.is_dark);
        }
    }
    y += box_h + 14.0f;

    // Metadata details
    auto meta_row = [&](const wchar_t* k, const std::wstring& v) {
        if (y + 20.0f > b.bottom - 48.0f) return;
        draw_text(k, {x, y, x + 64.0f, y + 20.0f}, fmt_small_.Get(), br_muted.Get());
        draw_text(v, {x + 68.0f, y, x + cw, y + 20.0f}, fmt_small_.Get(), br_text.Get());
        y += 22.0f;
    };
    meta_row(L"类型", preview_data_.type_label);
    if (preview_data_.kind != PreviewKind::Folder || preview_data_.size_bytes > 0) {
        meta_row(L"大小", core::FormatFileSize(preview_data_.size_bytes));
    }
    if (preview_data_.image_w > 0 && preview_data_.image_h > 0) {
        meta_row(L"尺寸", std::to_wstring(preview_data_.image_w) + L" × " + std::to_wstring(preview_data_.image_h));
    }
    meta_row(L"修改时间", core::FormatFileTimeShort(preview_data_.modified_ft));
    meta_row(L"路径", preview_data_.full_path);

    // Quick action buttons
    y += 10.0f;
    auto act_btn = [&](const wchar_t* lbl, float bx, float bw, HitKind k) {
        const ui::RectF r{bx, y, bx + bw, y + 28.0f};
        const int idx = static_cast<int>(hits_.size());
        hits_.push_back({r, k, 0, 0});
        dc->FillRoundedRectangle(ToRounded(r, 6.0f), (idx == hovered_hit_) ? br_hover.Get() : br_active.Get());
        dc->DrawRoundedRectangle(ToRounded(r, 6.0f), br_border.Get(), 1.0f);
        draw_text(lbl, r, fmt_center_.Get(), br_text.Get());
    };
    if (y + 32.0f < b.bottom) {
        act_btn(L"打开", x, 64.0f, HitKind::PreviewOpenBtn);
        act_btn(L"重命名", x + 70.0f, 68.0f, HitKind::PreviewRenameBtn);
        act_btn(L"属性", x + 144.0f, 58.0f, HitKind::PreviewPropsBtn);
        if (preview_data_.kind == PreviewKind::Archive) {
            y += 34.0f;
            if (y + 30.0f < b.bottom) {
                act_btn(L"解压到同名文件夹", x, cw, HitKind::PreviewExtractBtn);
            }
        }
    }
}

std::wstring BlinkWindow::BuildEntryThumbCacheKey(int pane_remote_idx, const std::wstring& full_path,
                                                  uint64_t size_bytes, uint64_t modified_ft) const {
    if (pane_remote_idx < 0 || pane_remote_idx >= static_cast<int>(remotes_.size())) {
        return full_path;
    }
    const auto& prof = remotes_[static_cast<size_t>(pane_remote_idx)];
    return remote::RemotePeerKey(prof) + L"|" + remote::NormalizeRemotePath(full_path) + L"|" +
           std::to_wstring(size_bytes) + L"|" + std::to_wstring(modified_ft);
}

bool BlinkWindow::TryDrawEntryThumbnail(ID2D1DeviceContext* dc, const ui::RectF& bounds,
                                        const std::wstring& full_path, const std::wstring& file_name,
                                        core::FileCategory category, uint64_t size_bytes,
                                        bool is_cloud_offline, float corner_radius,
                                        int pane_remote_idx, uint64_t modified_ft) {
    if (category != core::FileCategory::Video &&
        category != core::FileCategory::Image &&
        category != core::FileCategory::Audio) {
        return false;
    }
    if (pane_remote_idx < 0 || pane_remote_idx >= static_cast<int>(remotes_.size())) {
        return ui::TryDrawMediaThumbnail(dc, bounds, full_path, category, is_cloud_offline, false, corner_radius, modified_ft);
    }

    const std::wstring cache_key = BuildEntryThumbCacheKey(pane_remote_idx, full_path, size_bytes, modified_ft);

    // Zero-allocation fast path when thumbnail is already Ready, Pending (promoted to LIFO head), or Failed!
    bool already_known = false;
    if (ui::TryDrawCachedRemoteThumbnail(dc, bounds, cache_key, category, corner_radius, already_known)) {
        return true;
    }
    if (already_known) {
        return false;
    }

    const remote::RemoteProfile prof = remotes_[static_cast<size_t>(pane_remote_idx)];
    const float dpi_scale = std::clamp(host_.Dpi() / 96.0f, 1.0f, 3.0f);
    const int target_px = std::clamp(
        static_cast<int>(std::ceil(std::max(bounds.Width(), bounds.Height()) * dpi_scale * 1.25f)),
        240, 384);

    return ui::TryDrawRemoteThumbnail(
        dc, bounds, cache_key, category, corner_radius,
        [prof, full_path, file_name, category, size_bytes, modified_ft, target_px](
            uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) -> bool {
            return FetchRemoteEntryThumbnail(
                prof, full_path, file_name, category, size_bytes, modified_ft, target_px,
                out_w, out_h, out_bgra);
        });
}

void BlinkWindow::TouchEntryThumbnailIfPending(const std::wstring& full_path, uint64_t size_bytes,
                                               int pane_remote_idx, uint64_t modified_ft) const noexcept {
    if (pane_remote_idx < 0 || pane_remote_idx >= static_cast<int>(remotes_.size())) {
        ui::TouchPendingMediaThumbnail(full_path);
        return;
    }
    const std::wstring cache_key = BuildEntryThumbCacheKey(pane_remote_idx, full_path, size_bytes, modified_ft);
    ui::TouchPendingRemoteThumbnail(cache_key);
}

void BlinkWindow::PrefetchEntryThumbnail(const std::wstring& full_path, const std::wstring& file_name,
                                         core::FileCategory category, uint64_t size_bytes,
                                         bool is_cloud_offline, int pane_remote_idx,
                                         uint64_t modified_ft, int target_px) {
    if (category != core::FileCategory::Video &&
        category != core::FileCategory::Image &&
        category != core::FileCategory::Audio) {
        return;
    }
    if (pane_remote_idx < 0 || pane_remote_idx >= static_cast<int>(remotes_.size())) {
        if (!ui::IsMediaThumbnailKnown(full_path, modified_ft)) {
            ui::PrefetchMediaThumbnail(full_path, category, is_cloud_offline, modified_ft);
        }
        return;
    }

    const std::wstring cache_key = BuildEntryThumbCacheKey(pane_remote_idx, full_path, size_bytes, modified_ft);
    if (ui::IsRemoteThumbnailKnown(cache_key)) {
        return;
    }

    const remote::RemoteProfile prof = remotes_[static_cast<size_t>(pane_remote_idx)];
    const int clamped_target = std::clamp(target_px, 240, 384);
    ui::PrefetchRemoteThumbnail(
        cache_key, category,
        [prof, full_path, file_name, category, size_bytes, modified_ft, clamped_target](
            uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_bgra) -> bool {
            return FetchRemoteEntryThumbnail(
                prof, full_path, file_name, category, size_bytes, modified_ft, clamped_target,
                out_w, out_h, out_bgra);
        });
}

} // namespace blink::app
