#include "BlinkWindow.h"
#include "RemoteDialog.h"

#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <commdlg.h>
#include <fstream>
#include <psapi.h>
#include <shellapi.h>

namespace blink::app {

namespace {

double CurrentWorkingSetMb() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    return 0.0;
}

} // namespace

void BlinkWindow::NavigatePane(int tab_idx, int pane_idx, const std::wstring& raw_path, bool push_history) {
    if (tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    if (pane_idx < 0 || pane_idx > 1) return;

    auto& pane = tabs_[static_cast<size_t>(tab_idx)].panes[pane_idx];
    const std::wstring norm = core::NormalizeDirectoryPath(raw_path);
    active_remote_idx_ = -1;
    active_remote_dir_.clear();
    const bool same_dir = (!norm.empty() && !pane.is_search_view &&
                           core::ToLowerFast(pane.current_path) == core::ToLowerFast(norm));
    if (same_dir) {
        pane.preserve_scroll_next_load = true;
        pane.saved_scroll_y = pane.scroll_y.target;
        pane.saved_focused_row = pane.focused_row;
    } else {
        pane.preserve_scroll_next_load = false;
        if (tab_idx == active_tab_ && !norm.empty()) {
            pane_enter_anim_[pane_idx].Snap(0.0f);
            pane_enter_anim_[pane_idx].target = 1.0f;
            KickAnimation();
        }
    }
    pane.current_path = norm;
    pane.filter_text.clear();
    pane.is_search_view = false;
    pane.entry_full_paths.clear();
    pane.total_search_matches = 0;
    pane.error_message.clear();
    pane.load_generation++;
    if (push_history) {
        pane.PushHistory(norm);
    }

    if (norm.empty()) {
        pane.is_loading = false;
        pane.entries.clear();
        pane.visible_indices.clear();
        pane.selected.clear();
        pane.scroll_y.Snap(0.0f);
        if (tab_idx == active_tab_) SyncPaneWatchers();
        Render();
        return;
    }

    if (tab_idx == active_tab_) SyncPaneWatchers();

    pane.is_loading = true;
    const uint64_t gen = pane.load_generation;
    const bool show_hidden = settings_.show_hidden;
    HWND target = hwnd_;

    pool_.Post(core::TaskLane::Realtime, [this, target, tab_idx, pane_idx, gen, norm, show_hidden]() {
        core::DirectoryListing listing = core::EnumerateDirectory(norm, show_hidden);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            listing_queue_.push({tab_idx, pane_idx, gen, std::move(listing)});
        }
        PostMessageW(target, kMsgListingReady, 0, 0);
    });
    Render();
}

void BlinkWindow::GoBack() {
    if (active_remote_idx_ >= 0 && active_remote_idx_ < static_cast<int>(remotes_.size())) {
        std::wstring d = active_remote_dir_;
        while (d.size() > 1 && d.back() == L'/') d.pop_back();
        if (d.size() > 1) {
            GoUp();
            return;
        }
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (!pane.CanGoBack()) return;
    pane.history_index--;
    NavigatePane(active_tab_, p, pane.history[static_cast<size_t>(pane.history_index)], false);
}

void BlinkWindow::GoForward() {
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (!pane.CanGoForward()) return;
    pane.history_index++;
    NavigatePane(active_tab_, p, pane.history[static_cast<size_t>(pane.history_index)], false);
}

void BlinkWindow::GoUp() {
    if (active_remote_idx_ >= 0 && active_remote_idx_ < static_cast<int>(remotes_.size())) {
        std::wstring d = active_remote_dir_;
        while (d.size() > 1 && d.back() == L'/') d.pop_back();
        const size_t slash = d.find_last_of(L'/');
        const std::wstring parent = (slash == std::wstring::npos || slash == 0) ? L"/" : d.substr(0, slash);
        BrowseRemoteProfile(active_remote_idx_, parent);
        return;
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (!pane.CanGoUp()) return;
    NavigatePane(active_tab_, p, core::ParentDirectoryPath(pane.current_path), true);
}

void BlinkWindow::RefreshActivePane() {
    if (active_remote_idx_ >= 0 && active_remote_idx_ < static_cast<int>(remotes_.size())) {
        remote::ClearRemoteListCache();
        BrowseRemoteProfile(active_remote_idx_, active_remote_dir_);
        return;
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    if (ws.panes[p].current_path.empty()) {
        QueryDrivesAsync();
    } else {
        NavigatePane(active_tab_, p, ws.panes[p].current_path, false);
    }
}

void BlinkWindow::ActivateVisibleItem(int pane_idx, int vis_idx) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    auto& pane = ws.panes[pane_idx];
    const auto* entry = pane.EntryAtVisible(vis_idx);
    if (!entry) return;

    const std::wstring full = pane.FullPathAtVisible(vis_idx);
    if (active_remote_idx_ >= 0 && active_remote_idx_ < static_cast<int>(remotes_.size())) {
        if (entry->is_directory) {
            BrowseRemoteProfile(active_remote_idx_, full);
        } else {
            DownloadRemoteItem(full, entry->name);
        }
        return;
    }
    if (entry->is_directory) {
        NavigatePane(active_tab_, pane_idx, full, true);
    } else {
        // Use nullptr verb so Windows uses the default association or shows "Open With" for
        // extensionless / dot files (README, Makefile, .env) instead of failing!
        ShellExecuteW(hwnd_, nullptr, full.c_str(), nullptr, pane.current_path.c_str(), SW_SHOWNORMAL);
    }
}

void BlinkWindow::DrainListingResults() {
    std::queue<AsyncListingResult> ready;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        std::swap(ready, listing_queue_);
    }

    bool any_applied = false;
    while (!ready.empty()) {
        auto item = std::move(ready.front());
        ready.pop();
        if (item.tab_idx >= 0 && item.tab_idx < static_cast<int>(tabs_.size()) &&
            (item.pane_idx == 0 || item.pane_idx == 1)) {
            auto& target_pane = tabs_[static_cast<size_t>(item.tab_idx)].panes[item.pane_idx];
            target_pane.ApplyListing(std::move(item.listing), item.generation);
            if (active_remote_idx_ >= 0 && target_pane.is_search_view) {
                target_pane.entry_full_paths.clear();
                target_pane.entry_full_paths.reserve(target_pane.entries.size());
                std::wstring base;
                for (wchar_t ch : active_remote_dir_) {
                    if (ch == L'\\') ch = L'/';
                    if (ch == L'/' && !base.empty() && base.back() == L'/') continue;
                    base.push_back(ch);
                }
                if (base.empty() || base.back() != L'/') base.push_back(L'/');
                for (const auto& e : target_pane.entries) {
                    target_pane.entry_full_paths.push_back(base + e.name);
                }
            }
            any_applied = true;
        }
    }

    if (any_applied) {
        Render();
        if (!opts_.bench_dir.empty() && !bench_completed_) {
            const auto& pane = tabs_[0].panes[0];
            if (!pane.is_loading && !pane.current_path.empty()) {
                bench_completed_ = true;
                working_set_mb_ = CurrentWorkingSetMb();
                if (!opts_.measure_out_path.empty()) {
                    std::ofstream out(opts_.measure_out_path, std::ios::binary | std::ios::trunc);
                    if (out) {
                        out << "bench_dir_entries=" << pane.entries.size() << "\n"
                            << "enum_ms=" << pane.last_load_ms << "\n"
                            << "render_frame_ms=" << last_frame_ms_ << "\n"
                            << "working_set_mb=" << working_set_mb_ << "\n"
                            << "startup_ms=" << startup_ms_ << "\n";
                    }
                }
                PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            }
        }
    }
}

void BlinkWindow::LoadIndexAsync() {
    const std::wstring idx_path = core::ResolveBestIndexPath();
    if (blk_index_.Open(idx_path)) {
        index_status_text_ = L"索引就绪 (" + std::to_wstring(blk_index_.NodeCount()) + L" 项)";
    } else {
        index_status_text_ = L"未建索引 (点⚡建立)";
    }
}

void BlinkWindow::RebuildIndexAsync() {
    if (index_building_) return;
    index_building_ = true;
    index_status_text_ = L"正在建立全盘索引...";
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::BackgroundUi, [this, target]() {
        std::vector<std::wstring> roots;
        for (const auto& d : core::EnumerateDrives()) {
            if (d.drive_type == DRIVE_FIXED) roots.push_back(d.root);
        }
        // Fallback: if non-admin, index user profile + D:\Work (fast!) if C:\ is huge;
        // BuildBlkIndex tries NTFS MFT first automatically when elevated!
        const std::wstring out = core::DefaultUserIndexPath();
        const auto stats = core::BuildBlkIndex(roots, out, &pool_, true);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            if (stats.error.empty()) {
                index_status_text_ = L"索引完成 (" + std::to_wstring(stats.node_count) + L" 项)";
            } else {
                index_status_text_ = L"索引失败：" + stats.error;
            }
        }
        PostMessageW(target, kMsgIndexReady, 0, 0);
    });
}

void BlinkWindow::RunGlobalSearch(const std::wstring& query) {
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    auto& pane = ws.Active();
    pane.filter_text = query;

    if (query.empty()) {
        if (pane.is_search_view) {
            NavigatePane(active_tab_, ws.split_mode ? ws.active_pane : 0, pane.current_path, false);
        } else {
            Render();
        }
        return;
    }

    if (!blk_index_.IsOpen()) {
        blk_index_.Open(core::ResolveBestIndexPath());
    }
    if (!blk_index_.IsOpen()) {
        pane.is_search_view = true;
        pane.entries.clear();
        pane.entry_full_paths.clear();
        pane.visible_indices.clear();
        pane.selected.clear();
        pane.error_message = L"尚未生成 BLK6 索引，请点击工具栏 ⚡ 按钮一键建索引（或运行 BlinkIndexService --build-now）";
        Render();
        return;
    }

    core::BlkSearchQuery q;
    q.text = query;
    q.max_results = 400;
    const auto res = blk_index_.Search(q, &pool_);

    pane.is_search_view = true;
    pane.is_loading = false;
    pane.error_message.clear();
    pane.last_load_ms = res.elapsed_ms;
    pane.total_search_matches = res.total_matches;
    pane.entries.clear();
    pane.entry_full_paths.clear();
    pane.entries.reserve(res.hits.size());
    pane.entry_full_paths.reserve(res.hits.size());

    for (const auto& h : res.hits) {
        core::FileEntry e;
        e.name = h.name;
        e.name_lower = core::ToLowerFast(h.name);
        e.is_directory = (h.flags & core::kBlkFlagDir) != 0;
        e.is_hidden = (h.flags & core::kBlkFlagHidden) != 0;
        e.is_reparse = (h.flags & core::kBlkFlagReparse) != 0;
        e.is_cloud_offline = (h.flags & core::kBlkFlagCloudOffline) != 0;
        e.size_bytes = h.size_bytes;
        e.modified_ft = h.modified_ft;
        if (!e.is_directory) {
            const size_t dot = e.name_lower.find_last_of(L'.');
            if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                e.extension = e.name_lower.substr(dot + 1);
            }
        }
        e.category = core::ClassifyExtension(e.extension, e.is_directory);
        pane.entries.push_back(std::move(e));
        pane.entry_full_paths.push_back(h.full_path);
    }

    pane.visible_indices.resize(pane.entries.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(pane.entries.size()); ++i) {
        pane.visible_indices[i] = i;
    }
    pane.selected.assign(pane.entries.size(), 0);
    pane.focused_row = pane.entries.empty() ? -1 : 0;
    pane.anchor_row = pane.focused_row;
    pane.scroll_y.Snap(0.0f);
    Render();
}

void BlinkWindow::AddRemoteConnection() {
    remote::RemoteProfile prof;
    if (!ShowAddRemoteConnectionDialog(hwnd_, prof, false, palette_.is_dark)) return;
    remotes_.push_back(prof);
    remote::SaveRemoteProfiles(remotes_);
    const int idx = static_cast<int>(remotes_.size()) - 1;
    BrowseRemoteProfile(idx, prof.remote_root);
}

void BlinkWindow::BrowseRemoteProfile(int remote_idx, const std::wstring& remote_dir) {
    if (remote_idx < 0 || remote_idx >= static_cast<int>(remotes_.size())) return;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];

    const auto prof = remotes_[static_cast<size_t>(remote_idx)];
    if (prof.protocol == remote::RemoteProtocol::Smb) {
        std::wstring unc, err;
        if (remote::SmbConnectShare(prof, unc, &err)) {
            NavigatePane(active_tab_, p, unc, true);
        } else {
            status_toast_ = err.empty() ? L"SMB 连接失败" : err;
            Render();
        }
        return;
    }

    active_remote_idx_ = remote_idx;
    active_remote_dir_ = remote_dir.empty() ? L"/" : remote_dir;
    SyncPaneWatchers();

    pane.current_path = (prof.protocol == remote::RemoteProtocol::Sftp ? L"sftp://" : L"webdav://") +
                        prof.name + L" " + active_remote_dir_;
    pane.is_search_view = true; // Reuse entry_full_paths for remote paths
    pane.is_loading = true;
    pane.error_message.clear();
    pane.load_generation++;
    const uint64_t gen = pane.load_generation;
    const int t = active_tab_;
    const std::wstring dir_copy = active_remote_dir_;
    HWND target = hwnd_;
    Render();

    pool_.Post(core::TaskLane::HeavyIo, [this, target, t, p, gen, prof, dir_copy]() {
        const auto res = remote::RemoteList(prof, dir_copy);
        core::DirectoryListing listing;
        listing.path = dir_copy;
        if (!res.ok) {
            listing.error_message = res.message;
        } else {
            for (const auto& re : res.entries) {
                core::FileEntry e;
                e.name = re.name;
                e.name_lower = core::ToLowerFast(re.name);
                e.is_directory = re.is_directory;
                e.size_bytes = re.size_bytes;
                if (!e.is_directory) {
                    const size_t dot = e.name_lower.find_last_of(L'.');
                    if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                        e.extension = e.name_lower.substr(dot + 1);
                    }
                }
                e.category = core::ClassifyExtension(e.extension, e.is_directory);
                listing.entries.push_back(std::move(e));
            }
        }
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            listing_queue_.push({t, p, gen, std::move(listing)});
        }
        PostMessageW(target, kMsgListingReady, 0, 0);
    });
}

void BlinkWindow::DownloadRemoteItem(const std::wstring& remote_path, const std::wstring& file_name) {
    if (active_remote_idx_ < 0 || active_remote_idx_ >= static_cast<int>(remotes_.size())) return;

    // RaiDrive-style seamless open: download to local cache (%TEMP%\BlinkRemoteCache)
    // in the background with our floating progress card, then immediately open with default app!
    wchar_t temp_buf[MAX_PATH * 2]{};
    GetTempPathW(static_cast<DWORD>(std::size(temp_buf)), temp_buf);
    const std::wstring cache_dir = std::wstring(temp_buf) + L"BlinkRemoteCache";
    CreateDirectoryW(cache_dir.c_str(), nullptr);
    const std::wstring local_path = core::JoinPath(cache_dir, file_name);

    const auto prof = remotes_[static_cast<size_t>(active_remote_idx_)];
    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_label_ = L"正在缓存并打开 " + file_name + L"…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, remote_path, local_path, file_name]() {
        const auto r = remote::RemoteDownload(prof, remote_path, local_path);
        std::wstring toast;
        if (r.ok) {
            ShellExecuteW(nullptr, nullptr, local_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            toast = L"已打开远端文件：" + file_name;
        } else {
            toast = r.message.empty() ? L"远端文件下载失败" : r.message;
        }
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::QueryDrivesAsync() {
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::Realtime, [this, target]() {
        auto drives = core::EnumerateDrives();
        auto places = core::EnumerateKnownPlaces();
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            drives_ = std::move(drives);
            places_ = std::move(places);
        }
        PostMessageW(target, kMsgDrivesReady, 0, 0);
    });
}

void BlinkWindow::PickWallpaperFile() {
    wchar_t file_buf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"图片文件 (*.png;*.jpg;*.jpeg;*.webp;*.bmp)\0*.png;*.jpg;*.jpeg;*.webp;*.bmp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file_buf));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        settings_.theme.background_image_path = file_buf;
        ReloadWallpaperBitmap();
        core::SaveSettings(settings_);
        Render();
    }
}

void BlinkWindow::ReloadWallpaperBitmap() {
    wallpaper_bmp_.Reset();
    if (!settings_.theme.background_image_path.empty() && host_.Context()) {
        wallpaper_bmp_ = ui::LoadBitmapFromFile(host_.Context(), settings_.theme.background_image_path);
    }
}

void BlinkWindow::ApplyCustomFolderColor(const std::wstring& color_key) {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    std::wstring target_dir;
    if (pane.focused_row >= 0) {
        const auto* e = pane.EntryAtVisible(pane.focused_row);
        if (e && e->is_directory) {
            target_dir = pane.FullPathAtVisible(pane.focused_row);
        }
    }
    if (target_dir.empty()) {
        target_dir = pane.current_path;
    }
    if (target_dir.empty()) return;

    const std::wstring key = core::ToLowerFast(core::NormalizeDirectoryPath(target_dir));
    if (color_key == L"gold") {
        settings_.theme.folder_icons.erase(key);
    } else {
        settings_.theme.folder_icons[key] = color_key;
    }
    core::SaveSettings(settings_);
    Render();
}

void BlinkWindow::RecordMetricsAndMaybeExit() {
    if (first_frame_recorded_) return;
    first_frame_recorded_ = true;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    startup_ms_ = static_cast<double>(now.QuadPart - opts_.start_qpc) * 1000.0 /
                  static_cast<double>(opts_.qpc_freq);
    working_set_mb_ = CurrentWorkingSetMb();

    if (opts_.measure_startup && opts_.bench_dir.empty()) {
        if (!opts_.measure_out_path.empty()) {
            std::ofstream out(opts_.measure_out_path, std::ios::binary | std::ios::trunc);
            if (out) {
                out << "startup_ms=" << startup_ms_ << "\n"
                    << "first_frame_ms=" << last_frame_ms_ << "\n"
                    << "working_set_mb=" << working_set_mb_ << "\n"
                    << "workers=" << pool_.WorkerCount() << "\n";
            }
        }
        PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    }
}

} // namespace blink::app
