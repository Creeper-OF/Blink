#include "BlinkWindow.h"
#include "RemoteDialog.h"

#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <commdlg.h>
#include <fstream>
#include <psapi.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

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

std::wstring ExtractExeFromCommandLine(const std::wstring& raw_cmd) {
    if (raw_cmd.empty()) return {};
    wchar_t expanded[MAX_PATH * 4]{};
    const DWORD en = ExpandEnvironmentStringsW(raw_cmd.c_str(), expanded, static_cast<DWORD>(std::size(expanded)));
    std::wstring s = (en > 0 && en < std::size(expanded)) ? std::wstring(expanded) : raw_cmd;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    if (s.empty()) return {};
    std::wstring cand;
    if (s.front() == L'"') {
        const size_t q2 = s.find(L'"', 1);
        if (q2 != std::wstring::npos) cand = s.substr(1, q2 - 1);
    } else {
        const size_t sp = s.find(L' ');
        cand = (sp != std::wstring::npos) ? s.substr(0, sp) : s;
    }
    const std::wstring low = core::ToLowerFast(cand);
    if (cand.empty() ||
        low.find(L"applicationframehost") != std::wstring::npos ||
        low.find(L"explorer.exe") != std::wstring::npos ||
        low.find(L"openwith.exe") != std::wstring::npos ||
        low.find(L"rundll32.exe") != std::wstring::npos) {
        return {};
    }
    if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return cand;
    return {};
}

std::wstring ReadRegString(HKEY root, const std::wstring& subkey, const wchar_t* value_name) {
    wchar_t buf[MAX_PATH * 4]{};
    DWORD bytes = sizeof(buf);
    DWORD type = 0;
    if (RegGetValueW(root, subkey.c_str(), value_name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                     &type, buf, &bytes) == ERROR_SUCCESS && buf[0] != L'\0') {
        return std::wstring(buf);
    }
    return {};
}

struct ResolvedMediaPlayer {
    std::wstring exe_path;   // Win32 desktop player (e.g. PotPlayer, VLC, mpv)
    std::wstring uwp_aumid;  // Modern Win11 UWP app (e.g. Microsoft.ZuneMusic_8wekyb3d8bbwe!Microsoft.ZuneMusic)
};

ResolvedMediaPlayer ResolveDefaultMediaPlayer(const std::wstring& file_name) {
    ResolvedMediaPlayer out;
    const size_t dot = file_name.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        const std::wstring ext = file_name.substr(dot);

        // 1. Official Windows 10/11 default app ProgId (handles UserChoiceLatest on Win11 24H2+!)
        std::wstring prog_id;
        {
            Microsoft::WRL::ComPtr<IApplicationAssociationRegistration> aar;
            if (SUCCEEDED(CoCreateInstance(CLSID_ApplicationAssociationRegistration, nullptr,
                                           CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&aar)))) {
                PWSTR raw_prog = nullptr;
                if (SUCCEEDED(aar->QueryCurrentDefault(ext.c_str(), AT_FILEEXTENSION, AL_EFFECTIVE, &raw_prog)) && raw_prog) {
                    prog_id = raw_prog;
                    CoTaskMemFree(raw_prog);
                }
            }
        }
        if (prog_id.empty()) {
            const std::wstring base = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + ext;
            prog_id = ReadRegString(HKEY_CURRENT_USER, base + L"\\UserChoiceLatest\\ProgId", L"ProgId");
            if (prog_id.empty()) {
                prog_id = ReadRegString(HKEY_CURRENT_USER, base + L"\\UserChoice", L"ProgId");
            }
        }
        if (!prog_id.empty()) {
            // 1a. Win32 desktop player registered under ProgId\shell\open\command
            const std::wstring cmd = ReadRegString(HKEY_CLASSES_ROOT, prog_id + L"\\shell\\open\\command", nullptr);
            out.exe_path = ExtractExeFromCommandLine(cmd);
            if (!out.exe_path.empty()) return out;

            // 1b. Modern Windows 11 UWP default app (e.g. Media Player / Movies & TV)
            const std::wstring aumid = ReadRegString(HKEY_CLASSES_ROOT, prog_id + L"\\Application", L"AppUserModelID");
            if (!aumid.empty()) {
                out.uwp_aumid = aumid;
                return out;
            }
        }

        // 2. AssocQueryStringW fallback (only for Win32 desktop apps; never falls back to legacy wmplayer.exe)
        wchar_t exe_buf[MAX_PATH * 2]{};
        DWORD sz = static_cast<DWORD>(std::size(exe_buf));
        if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_EXECUTABLE, ext.c_str(), L"open", exe_buf, &sz)) &&
            exe_buf[0] != L'\0') {
            out.exe_path = ExtractExeFromCommandLine(L"\"" + std::wstring(exe_buf) + L"\"");
            if (!out.exe_path.empty()) return out;
        }
        wchar_t cmd_buf[MAX_PATH * 4]{};
        DWORD csz = static_cast<DWORD>(std::size(cmd_buf));
        if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_COMMAND, ext.c_str(), L"open", cmd_buf, &csz)) &&
            cmd_buf[0] != L'\0') {
            out.exe_path = ExtractExeFromCommandLine(cmd_buf);
            if (!out.exe_path.empty()) return out;
        }
    }
    return out;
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
            DownloadRemoteItem(full, entry->name, entry->size_bytes);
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
            const bool gen_match = (target_pane.load_generation == item.generation);
            const std::wstring listing_path = item.listing.path;
            if (gen_match && target_pane.preserve_scroll_next_load) {
                // Capture the user's LIVE scroll position & focus right now (in case they scrolled
                // while background remote/local sync was in flight!)
                target_pane.saved_scroll_y = target_pane.scroll_y.target;
                target_pane.saved_focused_row = target_pane.focused_row;
            }
            target_pane.ApplyListing(std::move(item.listing), item.generation);
            if (gen_match && active_remote_idx_ >= 0 && target_pane.is_search_view) {
                target_pane.entry_full_paths.clear();
                target_pane.entry_full_paths.reserve(target_pane.entries.size());
                std::wstring base = remote::NormalizeRemotePath(listing_path);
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

    auto is_elevated = []() -> bool {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
        TOKEN_ELEVATION elev{};
        DWORD len = 0;
        const bool ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &len) && elev.TokenIsElevated != 0;
        CloseHandle(tok);
        return ok;
    };

    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const std::wstring svc_exe = core::JoinPath(core::ParentDirectoryPath(exe_buf), L"BlinkIndexService.exe");
    const bool has_svc_exe = (GetFileAttributesW(svc_exe.c_str()) != INVALID_FILE_ATTRIBUTES);
    const std::wstring out_path = core::DefaultUserIndexPath();

    bool use_uac_mft = false;
    if (!is_elevated() && has_svc_exe) {
        const int ans = MessageBoxW(
            hwnd_,
            L"是否使用管理员权限启动 NTFS MFT 极速建索引？\n\n"
            L"• 是（推荐）：直接读取 NTFS 主文件表，全盘通常仅需 2～5 秒\n"
            L"• 否：普通权限极速遍历（跳过 WinSxS 等系统冗余目录，约 10～30 秒）\n"
            L"• 取消：暂不重建",
            L"Blink — 全盘索引构建方式",
            MB_YESNOCANCEL | MB_ICONQUESTION);
        if (ans == IDCANCEL) return;
        use_uac_mft = (ans == IDYES);
    }

    // CRITICAL: Release MapViewOfFile handle BEFORE replacing index.blk6 on disk!
    blk_index_.Close();
    index_building_ = true;
    index_status_text_ = use_uac_mft ? L"正在等待 MFT 极速建索引…" : L"正在建立全盘索引…";
    Render();

    HWND target = hwnd_;
    if (use_uac_mft) {
        const std::wstring params = L"--build-now --out \"" + out_path + L"\"";
        SHELLEXECUTEINFOW sei{sizeof(sei)};
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.hwnd = hwnd_;
        sei.lpVerb = L"runas";
        sei.lpFile = svc_exe.c_str();
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;
        if (ShellExecuteExW(&sei) && sei.hProcess) {
            HANDLE hproc = sei.hProcess;
            const uint64_t t0 = GetTickCount64();
            pool_.Post(core::TaskLane::BackgroundUi, [this, target, hproc, t0]() {
                WaitForSingleObject(hproc, 120000);
                DWORD code = 1;
                GetExitCodeProcess(hproc, &code);
                CloseHandle(hproc);
                const double sec = static_cast<double>(GetTickCount64() - t0) / 1000.0;
                wchar_t msg[128]{};
                if (code == 0) {
                    swprintf_s(msg, L"NTFS MFT 全盘索引完成（%.1f 秒）", sec);
                } else {
                    swprintf_s(msg, L"MFT 索引构建失败（退出码 %lu）", code);
                }
                {
                    std::lock_guard<std::mutex> lock(data_mutex_);
                    status_toast_ = msg;
                }
                PostMessageW(target, kMsgIndexReady, 0, 0);
            });
            return;
        }
        // User declined UAC prompt: fall back to unprivileged fast walk
        index_status_text_ = L"已取消提权，改用普通极速扫描…";
        Render();
    }

    pool_.Post(core::TaskLane::BackgroundUi, [this, target, out_path]() {
        std::vector<std::wstring> roots;
        for (const auto& d : core::EnumerateDrives()) {
            if (d.drive_type == DRIVE_FIXED) roots.push_back(d.root);
        }
        auto on_progress = [this, target](const std::wstring& stage, uint32_t count) {
            wchar_t buf[128]{};
            if (count >= 10000) {
                swprintf_s(buf, L"%ls (%.1f 万项)", stage.c_str(), static_cast<double>(count) / 10000.0);
            } else {
                swprintf_s(buf, L"%ls (%u 项)", stage.c_str(), count);
            }
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                index_status_text_ = buf;
            }
            PostMessageW(target, kMsgIndexReady, 1, 0);
        };
        const auto stats = core::BuildBlkIndex(roots, out_path, &pool_, true, on_progress);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            if (stats.error.empty()) {
                wchar_t toast[160]{};
                swprintf_s(toast, L"全盘索引完成：%u 项 · %.1f 秒（%ls）",
                           stats.node_count, (stats.scan_ms + stats.write_ms) / 1000.0,
                           stats.used_mft ? L"NTFS MFT" : L"快速遍历");
                status_toast_ = toast;
                index_status_text_ = L"索引就绪 (" + std::to_wstring(stats.node_count) + L" 项)";
            } else {
                status_toast_ = L"索引失败：" + stats.error;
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
    if (!ShowAddRemoteConnectionDialog(hwnd_, prof, false, settings_.theme, palette_)) return;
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
    active_remote_dir_ = remote::NormalizeRemotePath(remote_dir);
    remote_states_[remote_idx] = remote::RemoteConnState::Syncing;
    SyncPaneWatchers();

    pane.current_path = (prof.protocol == remote::RemoteProtocol::Sftp ? L"sftp://" : L"webdav://") +
                        prof.name + L" " + active_remote_dir_;
    pane.is_search_view = true; // Reuse entry_full_paths for remote paths
    pane.error_message.clear();
    pane.load_generation++;
    const uint64_t gen = pane.load_generation;
    const int t = active_tab_;
    const std::wstring dir_copy = active_remote_dir_;
    HWND target = hwnd_;

    // Instant 0 ms paint from persistent disk cache if available
    std::vector<remote::RemoteEntry> cached_entries;
    const bool had_cache = remote::LoadCachedRemoteDir(prof, dir_copy, cached_entries);
    if (had_cache) {
        core::DirectoryListing cached_listing;
        cached_listing.path = dir_copy;
        for (const auto& re : cached_entries) {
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
            cached_listing.entries.push_back(std::move(e));
        }
        pane.ApplyListing(std::move(cached_listing), gen);
        pane.entry_full_paths.clear();
        pane.entry_full_paths.reserve(pane.entries.size());
        std::wstring base = dir_copy;
        if (base.empty() || base.back() != L'/') base.push_back(L'/');
        for (const auto& e : pane.entries) {
            pane.entry_full_paths.push_back(base + e.name);
        }
        pane.preserve_scroll_next_load = true;
        pane.saved_scroll_y = pane.scroll_y.target;
        pane.saved_focused_row = pane.focused_row;
    } else {
        pane.is_loading = true;
    }
    Render();

    pool_.Post(core::TaskLane::HeavyIo, [this, target, t, p, gen, prof, dir_copy, had_cache, remote_idx]() {
        const auto res = remote::RemoteList(prof, dir_copy);
        if (!res.ok && res.disconnected && had_cache) {
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                remote_states_[remote_idx] = remote::RemoteConnState::OfflineCached;
                transfer_result_toast_ = L"远端连接已断开，当前显示离线缓存";
            }
            PostMessageW(target, kMsgTransferDone, 1, 0);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            remote_states_[remote_idx] = res.ok
                ? remote::RemoteConnState::Connected
                : (res.not_found ? remote::RemoteConnState::NotFound : remote::RemoteConnState::Error);
        }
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

void BlinkWindow::DownloadRemoteItem(const std::wstring& remote_path, const std::wstring& file_name, uint64_t known_size) {
    if (active_remote_idx_ < 0 || active_remote_idx_ >= static_cast<int>(remotes_.size())) return;
    const auto prof = remotes_[static_cast<size_t>(active_remote_idx_)];

    // Priority 1: WinFsp on-demand chunk-streaming virtual mount (ZERO 127.0.0.1 port,
    // 100% native Windows default app compatibility for BOTH UWP Media Player & PotPlayer/VLC/Photos!)
    if (remote::IsStreamableMediaExtension(file_name) && remote::IsWinFspAvailable()) {
        const std::wstring vfs_path = remote::RegisterWinFspVirtualFile(prof, remote_path, file_name, known_size);
        if (!vfs_path.empty()) {
            ShellExecuteW(hwnd_, nullptr, vfs_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            status_toast_ = L"已通过虚拟流式挂载直接打开：" + file_name;
            Render();
            return;
        }
    }

    // Priority 2 (Fallback when WinFsp is not installed): local HTTP Range proxy for Win32 desktop players
    if (remote::IsStreamableMediaExtension(file_name)) {
        const auto player = ResolveDefaultMediaPlayer(file_name);
        if (!player.exe_path.empty()) {
            const std::wstring stream_url = remote::RegisterRemoteStreamUrl(prof, remote_path, file_name, known_size);
            if (!stream_url.empty()) {
                const std::wstring args = L"\"" + stream_url + L"\"";
                ShellExecuteW(hwnd_, L"open", player.exe_path.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL);
                status_toast_ = L"已直连流媒体播放：" + file_name;
                Render();
                return;
            }
        }
    }

    if (transfer_active_) {
        status_toast_ = L"当前已有传输任务正在进行，请稍候…";
        Render();
        return;
    }

    // Non-media files: download to local cache (%TEMP%\BlinkRemoteCache) then open with default app
    wchar_t temp_buf[MAX_PATH * 2]{};
    GetTempPathW(static_cast<DWORD>(std::size(temp_buf)), temp_buf);
    const std::wstring cache_dir = std::wstring(temp_buf) + L"BlinkRemoteCache";
    CreateDirectoryW(cache_dir.c_str(), nullptr);
    const std::wstring local_path = core::JoinPath(cache_dir, file_name);

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(known_size, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = L"正在缓存并打开 " + file_name + L"…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, remote_path, local_path, file_name]() {
        const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto prog = [this](uint64_t done, uint64_t total) -> bool {
            transfer_done_bytes_.store(done, std::memory_order_relaxed);
            if (total > 0) transfer_total_bytes_.store(total, std::memory_order_relaxed);
            return !transfer_cancel_.load(std::memory_order_relaxed);
        };
        const auto r = remote::RemoteDownload(prof, remote_path, local_path, prog);
        std::wstring toast;
        if (r.ok) {
            ShellExecuteW(nullptr, nullptr, local_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            toast = L"已打开远端文件：" + file_name;
        } else {
            toast = r.message.empty() ? L"远端文件下载失败" : r.message;
        }
        if (SUCCEEDED(hr_com)) CoUninitialize();
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::DownloadSelectedRemoteItemTo() {
    if (active_remote_idx_ < 0 || active_remote_idx_ >= static_cast<int>(remotes_.size())) return;
    if (transfer_active_) { status_toast_ = L"当前已有传输任务正在进行，请稍候…"; Render(); return; }
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (pane.focused_row < 0) return;
    const auto* e = pane.EntryAtVisible(pane.focused_row);
    if (!e || e->is_directory) return;
    const std::wstring remote_path = pane.FullPathAtVisible(pane.focused_row);

    wchar_t save_buf[MAX_PATH * 2]{};
    wcsncpy_s(save_buf, e->name.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = save_buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(save_buf));
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&ofn)) return;

    const auto prof = remotes_[static_cast<size_t>(active_remote_idx_)];
    const std::wstring local_path(save_buf);
    const std::wstring fname = e->name;
    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(e->size_bytes, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = L"正在下载 " + fname;
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, remote_path, local_path, fname]() {
        auto prog = [this](uint64_t done, uint64_t total) -> bool {
            transfer_done_bytes_.store(done, std::memory_order_relaxed);
            if (total > 0) transfer_total_bytes_.store(total, std::memory_order_relaxed);
            return !transfer_cancel_.load(std::memory_order_relaxed);
        };
        const auto r = remote::RemoteDownload(prof, remote_path, local_path, prog);
        std::wstring toast = r.ok ? (L"下载完成：" + fname)
                                  : (r.message.empty() ? L"远端下载失败" : r.message);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::PickAndUploadRemoteFiles() {
    if (active_remote_idx_ < 0 || active_remote_idx_ >= static_cast<int>(remotes_.size())) return;
    std::vector<wchar_t> buf(32768, L'\0');
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return;

    std::vector<std::wstring> files;
    const wchar_t* p = buf.data();
    const std::wstring dir(p);
    p += dir.size() + 1;
    if (*p == L'\0') {
        files.push_back(dir);
    } else {
        while (*p) {
            const std::wstring name(p);
            files.push_back(core::JoinPath(dir, name));
            p += name.size() + 1;
        }
    }
    UploadLocalFilesToRemote(std::move(files), active_remote_dir_);
}

void BlinkWindow::UploadLocalFilesToRemote(std::vector<std::wstring> local_files, std::wstring target_remote_dir) {
    if (local_files.empty() || active_remote_idx_ < 0 || active_remote_idx_ >= static_cast<int>(remotes_.size())) return;
    if (transfer_active_) { status_toast_ = L"当前已有传输任务正在进行，请稍候…"; Render(); return; }

    // Filter out directories for single-level file upload and sum total bytes
    std::vector<std::wstring> valid_files;
    uint64_t total_bytes = 0;
    for (const auto& f : local_files) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &fad) &&
            !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            valid_files.push_back(f);
            total_bytes += (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        }
    }
    if (valid_files.empty()) {
        status_toast_ = L"当前仅支持直接上传文件到远端目录";
        Render();
        return;
    }

    const auto prof = remotes_[static_cast<size_t>(active_remote_idx_)];
    const std::wstring base_dir = remote::NormalizeRemotePath(target_remote_dir);
    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(total_bytes, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = L"正在上传 " + std::to_wstring(valid_files.size()) + L" 个文件";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, valid_files = std::move(valid_files), base_dir]() {
        uint64_t done_prev = 0;
        size_t ok_cnt = 0;
        std::wstring last_err;
        for (const auto& lf : valid_files) {
            if (transfer_cancel_.load(std::memory_order_relaxed)) { last_err = L"上传已取消"; break; }
            const size_t sep = lf.find_last_of(L"\\/");
            const std::wstring leaf = (sep != std::wstring::npos) ? lf.substr(sep + 1) : lf;
            const std::wstring rdst = (base_dir == L"/") ? (L"/" + leaf) : (base_dir + L"/" + leaf);
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            uint64_t fsz = 0;
            if (GetFileAttributesExW(lf.c_str(), GetFileExInfoStandard, &fad)) {
                fsz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            }
            auto prog = [this, done_prev](uint64_t done, uint64_t) -> bool {
                transfer_done_bytes_.store(done_prev + done, std::memory_order_relaxed);
                return !transfer_cancel_.load(std::memory_order_relaxed);
            };
            const auto r = remote::RemoteUpload(prof, lf, rdst, prog);
            if (r.ok) {
                ++ok_cnt;
                done_prev += fsz;
                transfer_done_bytes_.store(done_prev, std::memory_order_relaxed);
            } else {
                last_err = r.message;
                break;
            }
        }
        std::wstring toast = (ok_cnt == valid_files.size())
            ? (L"上传完成 (" + std::to_wstring(ok_cnt) + L" 个文件)")
            : (last_err.empty() ? L"远端上传未全部完成" : last_err);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::CommitRemoteNewFolder(const std::wstring& folder_name) {
    if (folder_name.empty() || active_remote_idx_ < 0 || active_remote_idx_ >= static_cast<int>(remotes_.size())) return;
    if (folder_name.find_first_of(L"\\/") != std::wstring::npos) {
        status_toast_ = L"文件夹名称不能包含斜杠";
        Render();
        return;
    }
    const auto prof = remotes_[static_cast<size_t>(active_remote_idx_)];
    const std::wstring base = remote::NormalizeRemotePath(active_remote_dir_);
    const std::wstring target_dir = (base == L"/") ? (L"/" + folder_name) : (base + L"/" + folder_name);
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, target_dir, folder_name]() {
        const auto r = remote::RemoteMakeDir(prof, target_dir);
        std::wstring toast = r.ok ? (L"已新建远端文件夹：" + folder_name)
                                  : (r.message.empty() ? L"新建远端文件夹失败" : r.message);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::DeleteSelectedRemoteItem() {
    if (active_remote_idx_ < 0 || active_remote_idx_ >= static_cast<int>(remotes_.size())) return;
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (pane.focused_row < 0) return;
    const auto* e = pane.EntryAtVisible(pane.focused_row);
    if (!e) return;
    const std::wstring rpath = pane.FullPathAtVisible(pane.focused_row);
    const std::wstring prompt = L"确定要从远端服务器永久删除「" + e->name + L"」吗？\n\n远端删除不可恢复。";
    if (MessageBoxW(hwnd_, prompt.c_str(), L"Blink - 确认删除远端项",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    const auto prof = remotes_[static_cast<size_t>(active_remote_idx_)];
    const bool is_dir = e->is_directory;
    const std::wstring name = e->name;
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, rpath, is_dir, name]() {
        const auto r = remote::RemoteDelete(prof, rpath, is_dir);
        std::wstring toast = r.ok ? (L"已删除远端项：" + name)
                                  : (r.message.empty() ? L"删除远端项失败" : r.message);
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
