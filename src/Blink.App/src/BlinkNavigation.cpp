#include "BlinkWindow.h"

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
    pane.current_path = norm;
    pane.filter_text.clear();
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
        Render();
        return;
    }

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
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (!pane.CanGoUp()) return;
    NavigatePane(active_tab_, p, core::ParentDirectoryPath(pane.current_path), true);
}

void BlinkWindow::RefreshActivePane() {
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
            tabs_[static_cast<size_t>(item.tab_idx)].panes[item.pane_idx]
                .ApplyListing(std::move(item.listing), item.generation);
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
