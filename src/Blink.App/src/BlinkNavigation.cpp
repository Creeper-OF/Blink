#include "BlinkWindow.h"
#include "Blink/Core/Logger.h"
#include "FolderPickerDialog.h"
#include "RemoteDialog.h"

#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <unordered_set>
#include <commdlg.h>
#include <fstream>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <ole2.h>
#include <shobjidl.h>
#include <thread>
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

std::wstring EncodeRemotePin(const std::wstring& profile_name, const std::wstring& remote_dir) {
    return L"__BLINK_PIN_REMOTE__:" + profile_name + L":" + remote::NormalizeRemotePath(remote_dir);
}

bool DecodeRemotePin(const std::wstring& pin, std::wstring& out_profile_name, std::wstring& out_remote_dir) {
    static constexpr const wchar_t* kPrefix = L"__BLINK_PIN_REMOTE__:";
    if (!pin.starts_with(kPrefix)) return false;
    const std::wstring rest = pin.substr(std::wcslen(kPrefix));
    const size_t colon = rest.find(L':');
    if (colon == std::wstring::npos || colon == 0) return false;
    out_profile_name = rest.substr(0, colon);
    out_remote_dir = remote::NormalizeRemotePath(rest.substr(colon + 1));
    return true;
}

bool IsRemotePathInsideOrEqual(const std::wstring& child_raw, const std::wstring& parent_raw) {
    const std::wstring c = remote::NormalizeRemotePath(child_raw);
    const std::wstring p = remote::NormalizeRemotePath(parent_raw);
    if (c.empty() || p.empty()) return false;
    if (c == p) return true;
    if (p == L"/") return true;
    return c.size() > p.size() && c.starts_with(p) && c[p.size()] == L'/';
}

std::vector<RemoteDragItem> ExpandRemoteDragItems(const remote::RemoteProfile& prof,
                                                  const std::vector<RemoteDragItem>& roots) {
    std::vector<RemoteDragItem> out;
    out.reserve(roots.size() * 4);
    std::unordered_set<std::wstring> visited_dirs;
    constexpr size_t kMaxExpandedItems = 20000;
    constexpr int kMaxDepth = 32;

    std::function<void(const std::wstring&, const std::wstring&, bool, uint64_t, int)> walk =
        [&](const std::wstring& rel_name, const std::wstring& rpath, bool is_dir, uint64_t size_bytes, int depth) {
            if (out.size() >= kMaxExpandedItems) return;
            const std::wstring norm_r = remote::NormalizeRemotePath(rpath);
            out.push_back({rel_name, norm_r, is_dir, size_bytes});
            if (!is_dir || depth >= kMaxDepth) return;
            if (!visited_dirs.insert(norm_r).second) return;

            const auto listed = remote::RemoteList(prof, norm_r, true);
            if (!listed.ok) return;
            for (const auto& child : listed.entries) {
                if (out.size() >= kMaxExpandedItems) break;
                if (child.name.empty() || child.name == L"." || child.name == L"..") continue;
                const std::wstring child_r = (norm_r == L"/") ? (L"/" + child.name) : (norm_r + L"/" + child.name);
                const std::wstring child_rel = rel_name + L"\\" + child.name;
                walk(child_rel, child_r, child.is_directory, child.size_bytes, depth + 1);
            }
        };

    for (const auto& r : roots) {
        if (out.size() >= kMaxExpandedItems) break;
        walk(r.name, r.remote_path, r.is_directory, r.size_bytes, 0);
    }
    return out;
}

void BlinkWindow::NavigatePane(int tab_idx, int pane_idx, const std::wstring& raw_path, bool push_history) {
    if (tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    if (pane_idx < 0 || pane_idx > 1) return;
    if (IsInlineItemEditMode(edit_mode_) && inline_edit_tab_ == tab_idx && inline_edit_pane_ == pane_idx) {
        CommitEditOverlay(false);
    }

    auto& pane = tabs_[static_cast<size_t>(tab_idx)].panes[pane_idx];

    // Guardrail: never allow sftp:// or webdav:// (even if slash-mangled with '\') to fall through
    // into core::NormalizeDirectoryPath / Win32 FindFirstFileExW! Route directly to BrowseRemoteProfileInPane.
    if (remote::IsRemoteLocationUri(raw_path)) {
        int matched_ridx = -1;
        std::wstring parsed_rdir;
        std::wstring host_tok;
        if (remote::TryParseRemoteLocationUri(raw_path, remotes_, pane.remote_idx,
                                              matched_ridx, parsed_rdir, &host_tok) &&
            matched_ridx >= 0) {
            BrowseRemoteProfileInPane(tab_idx, pane_idx, matched_ridx, parsed_rdir, push_history);
            return;
        }
        pane.is_loading = false;
        pane.is_search_view = false;
        pane.entries.clear();
        pane.visible_indices.clear();
        pane.selected.clear();
        pane.error_message = L"未找到匹配的远端连接：" + (host_tok.empty() ? raw_path : host_tok);
        status_toast_ = pane.error_message;
        Render();
        return;
    }

    const std::wstring norm = core::NormalizeDirectoryPath(raw_path);
    pane.remote_idx = -1;
    pane.remote_dir.clear();
    pane.saved_remote_idx_before_search = -1;
    pane.saved_remote_dir_before_search.clear();
    const bool same_dir = (!norm.empty() && !pane.is_search_view &&
                           core::ToLowerFast(pane.current_path) == core::ToLowerFast(norm));
    if (!pane.pending_select_names.empty()) {
        // Explicit "Show in folder" / "/select" navigation: never let saved_scroll_y override target centering!
        pane.preserve_scroll_next_load = false;
    } else if (same_dir) {
        pane.preserve_scroll_next_load = true;
        pane.saved_scroll_y = pane.scroll_y.target;
        pane.saved_focused_row = pane.focused_row;
        pane.CaptureSelectionForReload();
    } else {
        pane.preserve_scroll_next_load = false;
        pane.ClearLocatedHighlight();
        if (tab_idx == active_tab_ && !norm.empty()) {
            pane_enter_anim_[pane_idx].Snap(0.0f);
            pane_enter_anim_[pane_idx].target = 1.0f;
            KickAnimation();
        }
    }
    const bool entering_rb = core::IsRecycleBinPath(norm);
    if (!same_dir && !norm.empty()) {
        const std::wstring skey = entering_rb
            ? std::wstring(L"special:recycle_bin")
            : core::MakeLocalViewScopeKey(norm);
        const auto vprefs = core::ResolveFolderViewPrefs(settings_, skey, entering_rb);
        pane.view_mode = vprefs.view_mode;
        pane.sort_field = vprefs.sort_field;
        pane.sort_asc = vprefs.sort_asc;
        pane.group_by = vprefs.group_by;
    }
    pane.current_path = norm;
    pane.filter_text.clear();
    pane.is_search_view = false;
    if (!entering_rb) pane.recycle_items.clear();
    pane.entry_full_paths.clear();
    pane.total_search_matches = 0;
    pane.error_message.clear();
    pane.load_generation++;
    if (!same_dir && folder_size_cancel_[pane_idx]) {
        folder_size_cancel_[pane_idx]->store(true, std::memory_order_relaxed);
        folder_size_cancel_[pane_idx].reset();
    }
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

    pane.is_loading = !(same_dir && !pane.entries.empty());
    const uint64_t gen = pane.load_generation;
    const bool show_hidden = settings_.show_hidden;
    HWND target = hwnd_;

    pool_.Post(core::TaskLane::Realtime, [this, target, tab_idx, pane_idx, gen, norm, show_hidden, entering_rb]() {
        if (entering_rb) {
            LARGE_INTEGER fq{}, t0{}, t1{};
            QueryPerformanceFrequency(&fq);
            QueryPerformanceCounter(&t0);
            auto rb_items = ops::EnumerateSystemRecycleBin();
            QueryPerformanceCounter(&t1);
            core::DirectoryListing dummy;
            dummy.path = norm;
            dummy.elapsed_ms = (fq.QuadPart > 0)
                ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart))
                : 0.0;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                listing_queue_.push({tab_idx, pane_idx, gen, std::move(dummy), true, std::move(rb_items)});
            }
            PostMessageW(target, kMsgListingReady, 0, 0);
            return;
        }
        core::DirectoryListing listing = core::EnumerateDirectory(norm, show_hidden);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            listing_queue_.push({tab_idx, pane_idx, gen, std::move(listing), false, {}});
        }
        PostMessageW(target, kMsgListingReady, 0, 0);
    });
    Render();
}

namespace {

constexpr const wchar_t* kHistRemotePrefix = L"__BLINK_HIST_REMOTE__:";

std::wstring EncodeRemoteHistory(int remote_idx, const std::wstring& remote_dir) {
    return std::wstring(kHistRemotePrefix) + std::to_wstring(remote_idx) + L":" +
           remote::NormalizeRemotePath(remote_dir);
}

bool DecodeRemoteHistory(const std::wstring& entry, int& out_ridx, std::wstring& out_rdir) {
    if (!entry.starts_with(kHistRemotePrefix)) return false;
    const std::wstring rest = entry.substr(std::wcslen(kHistRemotePrefix));
    const size_t colon = rest.find(L':');
    if (colon == std::wstring::npos) return false;
    try {
        out_ridx = std::stoi(rest.substr(0, colon));
    } catch (...) {
        return false;
    }
    out_rdir = rest.substr(colon + 1);
    return true;
}

} // namespace

void BlinkWindow::ClearRemoteProfileReferences(int removed_idx) {
    for (auto& ws : tabs_) {
        for (int p = 0; p < 2; ++p) {
            auto& pn = ws.panes[p];
            if (pn.remote_idx == removed_idx) {
                pn.remote_idx = -1;
                pn.remote_dir.clear();
                pn.current_path.clear();
                pn.entries.clear();
                pn.entry_full_paths.clear();
                pn.visible_indices.clear();
                pn.selected.clear();
                pn.focused_row = -1;
            } else if (pn.remote_idx > removed_idx) {
                --pn.remote_idx;
            }

            if (pn.saved_remote_idx_before_search == removed_idx) {
                pn.saved_remote_idx_before_search = -1;
                pn.saved_remote_dir_before_search.clear();
            } else if (pn.saved_remote_idx_before_search > removed_idx) {
                --pn.saved_remote_idx_before_search;
            }

            std::vector<std::wstring> new_hist;
            new_hist.reserve(pn.history.size());
            int new_hidx = pn.history_index;
            for (int hi = 0; hi < static_cast<int>(pn.history.size()); ++hi) {
                int hr = -1;
                std::wstring hd;
                if (DecodeRemoteHistory(pn.history[static_cast<size_t>(hi)], hr, hd)) {
                    if (hr == removed_idx) {
                        if (hi <= new_hidx) --new_hidx;
                        continue;
                    }
                    if (hr > removed_idx) {
                        new_hist.push_back(EncodeRemoteHistory(hr - 1, hd));
                        continue;
                    }
                }
                new_hist.push_back(pn.history[static_cast<size_t>(hi)]);
            }
            pn.history = std::move(new_hist);
            pn.history_index = pn.history.empty()
                ? -1
                : std::clamp(new_hidx, 0, static_cast<int>(pn.history.size()) - 1);
        }
    }

    for (auto it = closed_tabs_.begin(); it != closed_tabs_.end();) {
        if (it->remote_idx == removed_idx) {
            it = closed_tabs_.erase(it);
        } else {
            if (it->remote_idx > removed_idx) --it->remote_idx;
            ++it;
        }
    }

    if (remote_clipboard_.remote_idx == removed_idx) {
        remote_clipboard_ = {};
    } else if (remote_clipboard_.remote_idx > removed_idx) {
        --remote_clipboard_.remote_idx;
    }
    sidebar_tree_.ClearAll();
}

namespace {

} // namespace

void BlinkWindow::GoBack() {
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (!pane.CanGoBack()) {
        if (IsPaneRemote(pane)) {
            std::wstring d = pane.remote_dir;
            while (d.size() > 1 && d.back() == L'/') d.pop_back();
            if (d.size() > 1) {
                GoUp();
                return;
            }
        }
        return;
    }
    pane.history_index--;
    const std::wstring target = pane.history[static_cast<size_t>(pane.history_index)];
    int ridx = -1;
    std::wstring rdir;
    if (DecodeRemoteHistory(target, ridx, rdir) && ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
        BrowseRemoteProfileInPane(active_tab_, p, ridx, rdir, false);
    } else {
        NavigatePane(active_tab_, p, target, false);
    }
}

void BlinkWindow::GoForward() {
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (!pane.CanGoForward()) return;
    pane.history_index++;
    const std::wstring target = pane.history[static_cast<size_t>(pane.history_index)];
    int ridx = -1;
    std::wstring rdir;
    if (DecodeRemoteHistory(target, ridx, rdir) && ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
        BrowseRemoteProfileInPane(active_tab_, p, ridx, rdir, false);
    } else {
        NavigatePane(active_tab_, p, target, false);
    }
}

void BlinkWindow::GoUp() {
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (IsPaneRemote(pane)) {
        std::wstring d = pane.remote_dir;
        while (d.size() > 1 && d.back() == L'/') d.pop_back();
        const size_t slash = d.find_last_of(L'/');
        const std::wstring parent = (slash == std::wstring::npos || slash == 0) ? L"/" : d.substr(0, slash);
        BrowseRemoteProfileInPane(active_tab_, p, pane.remote_idx, parent);
        return;
    }
    if (!pane.CanGoUp()) return;
    NavigatePane(active_tab_, p, core::ParentDirectoryPath(pane.current_path), true);
}

void BlinkWindow::RefreshActivePane() {
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[p];
    if (IsPaneRemote(pane)) {
        remote::RemoveCachedRemoteDir(remotes_[static_cast<size_t>(pane.remote_idx)], pane.remote_dir);
        RefreshExpandedSidebarNodesForRemoteDir(pane.remote_idx, pane.remote_dir);
        BrowseRemoteProfileInPane(active_tab_, p, pane.remote_idx, pane.remote_dir, false);
        return;
    }
    if (pane.current_path.empty()) {
        QueryDrivesAsync();
    } else {
        RefreshExpandedSidebarNodesForLocalDir(pane.current_path);
        NavigatePane(active_tab_, p, pane.current_path, false);
    }
}

void BlinkWindow::RefreshAllLocalAndRecyclePanes() {
    bool any_refreshed = false;
    for (int t = 0; t < static_cast<int>(tabs_.size()); ++t) {
        auto& ws = tabs_[static_cast<size_t>(t)];
        const int pane_count = ws.split_mode ? 2 : 1;
        for (int p = 0; p < pane_count; ++p) {
            auto& pane = ws.panes[p];
            if (IsPaneRemote(pane) || pane.is_search_view || pane.current_path.empty()) {
                continue;
            }
            if (!pane.IsRecycleBin()) {
                RefreshExpandedSidebarNodesForLocalDir(pane.current_path);
            }
            NavigatePane(t, p, pane.current_path, false);
            any_refreshed = true;
        }
    }
    if (!any_refreshed) {
        Render();
    }
}

void BlinkWindow::SetSplitPaneEnabled(bool enable) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    ws.split_mode = enable;
    if (!ws.split_mode) {
        compare_mode_ = false;
        ws.active_pane = 0;
    }
    SyncPaneWatchers();
    SyncShellSelectFolder();

    if (ws.split_mode &&
        !IsPaneRemote(ws.panes[1]) &&
        ws.panes[1].current_path.empty() &&
        !ws.panes[1].is_search_view) {
        const auto& left = ws.panes[0];
        ws.panes[1].view_mode = left.view_mode;
        ws.panes[1].sort_field = left.sort_field;
        ws.panes[1].sort_asc = left.sort_asc;
        ws.panes[1].group_by = left.group_by;
        if (IsPaneRemote(left)) {
            BrowseRemoteProfileInPane(active_tab_, 1, left.remote_idx, left.remote_dir, true);
        } else if (!left.current_path.empty() && !left.is_search_view) {
            NavigatePane(active_tab_, 1, left.current_path, true);
        }
    }

    settings_.split_pane = ws.split_mode;
    core::SaveSettings(settings_);
    Render();
}

void BlinkWindow::RequestLaunchLocalFile(const std::wstring& raw_file_path,
                                         const std::wstring& raw_work_dir,
                                         bool force_runas) {
    if (raw_file_path.empty()) return;

    // Translate dual-mapped WinFsp drive letter (e.g. Z:\...) -> global NTFS mount dir
    // (%LOCALAPPDATA%\BlinkV2\Mounts\...) so UAC-elevated Admin .exes see the real path.
    const std::wstring launch_file = remote::ResolveMountedLaunchPath(raw_file_path);
    const std::wstring launch_dir = raw_work_dir.empty()
        ? core::ParentDirectoryPath(launch_file)
        : remote::ResolveMountedLaunchPath(raw_work_dir);

    const size_t sep = launch_file.find_last_of(L"\\/");
    const std::wstring leaf = (sep != std::wstring::npos && sep + 1 < launch_file.size())
        ? launch_file.substr(sep + 1)
        : launch_file;

    // Single-flight deduplication: prevent repeated double-clicks while Windows Defender / SmartScreen
    // is hashing a huge 300+ MB installer from spawning concurrent 100% CPU full-file scans!
    if (!ops::TryAcquireSingleFlightLaunch(launch_file, 12000)) {
        status_toast_ = L"正在等待系统安全校验或管理员授权：" + leaf + L"…";
        Render();
        return;
    }

    status_toast_ = (force_runas ? L"正在请求管理员权限启动：" : L"正在启动：") + leaf + L"…";
    Render();

    const bool is_slow_or_mounted = core::IsPotentiallySlowOrVirtualPath(raw_file_path) ||
                                    remote::IsPathOnMountedRemoteDrive(raw_file_path);
    if (is_slow_or_mounted) {
        // Slow UNC / WinFsp network mounts: run on a dedicated OleInitialize STA thread so a stalled
        // network link never blocks the Blink UI window, while keeping full COM STA + runas fallback.
        HWND notify_hwnd = hwnd_;
        std::thread([this, notify_hwnd, launch_file, launch_dir, force_runas]() {
            const HRESULT hr_ole = OleInitialize(nullptr);
            const auto res = ops::ExecuteShellLaunchSync(nullptr, launch_file, launch_dir, force_runas);
            ops::ReleaseSingleFlightLaunch(launch_file);
            if (!res.ok && !res.message.empty()) {
                {
                    std::lock_guard<std::mutex> lk(data_mutex_);
                    pending_launch_toast_ = res.message;
                }
                if (notify_hwnd && IsWindow(notify_hwnd)) {
                    PostMessageW(notify_hwnd, kMsgShellLaunchToast, 0, 0);
                }
            }
            if (SUCCEEDED(hr_ole)) OleUninitialize();
        }).detach();
        return;
    }

    // Standard local files & installers (including browser-downloaded UAC requireAdministrator packages
    // like BaiduNetdisk_Setup.exe): dispatch onto the Main UI STA Thread that owns hwnd_ on the very
    // next message-loop turn (after DComp has presented the "正在启动…" toast and WM_LBUTTONDBLCLK returned).
    // Same-thread hwnd_ + OleInitialize guarantees 100% Explorer-identical compatibility with STA
    // IAttachmentExecute (Zone.Identifier), Win11 SmartScreen XAML IInitializeWithWindow, and UAC consent.exe!
    {
        std::lock_guard<std::mutex> lk(data_mutex_);
        pending_shell_launches_.push({launch_file, launch_dir, force_runas});
    }
    if (hwnd_ && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, kMsgDeferredShellLaunch, 0, 0);
    } else {
        ops::ReleaseSingleFlightLaunch(launch_file);
    }
}

void BlinkWindow::DrainDeferredShellLaunches() {
    std::queue<PendingShellLaunch> q;
    {
        std::lock_guard<std::mutex> lk(data_mutex_);
        std::swap(q, pending_shell_launches_);
    }
    while (!q.empty()) {
        const auto item = std::move(q.front());
        q.pop();
        const auto res = ops::ExecuteShellLaunchSync(hwnd_, item.file_path, item.working_dir, item.force_runas);
        ops::ReleaseSingleFlightLaunch(item.file_path);

        const size_t sep = item.file_path.find_last_of(L"\\/");
        const std::wstring leaf = (sep != std::wstring::npos && sep + 1 < item.file_path.size())
            ? item.file_path.substr(sep + 1)
            : item.file_path;
        status_toast_ = res.ok ? (L"已启动：" + leaf) : res.message;
        Render();
    }
}

void BlinkWindow::ActivateVisibleItem(int pane_idx, int vis_idx, bool force_runas) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    auto& pane = ws.panes[pane_idx];
    const auto* entry = pane.EntryAtVisible(vis_idx);
    if (!entry) return;

    if (pane.IsRecycleBin()) {
        const uint32_t raw_i = pane.visible_indices[static_cast<size_t>(vis_idx)];
        const std::wstring orig = (raw_i < pane.recycle_items.size())
            ? pane.recycle_items[raw_i].original_path
            : entry->name;
        const std::wstring msg = L"该项目位于回收站中：\n" + orig + L"\n\n是否将其还原到原位置？";
        if (MessageBoxW(hwnd_, msg.c_str(), L"Blink — 回收站项目", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            pane.ClickRow(vis_idx, false, false);
            RestoreSelectedRecycleBinItems(false);
        }
        return;
    }

    const std::wstring full = pane.FullPathAtVisible(vis_idx);
    if (IsPaneRemote(pane)) {
        if (entry->is_directory) {
            BrowseRemoteProfileInPane(active_tab_, pane_idx, pane.remote_idx, full);
        } else {
            // If this remote is already mounted locally via WinFsp, launch directly from the mounted
            // NTFS path so multi-file portable suites (e.g. 图吧工具箱) see all sibling DLLs & tools!
            if (pane.remote_idx >= 0 && pane.remote_idx < static_cast<int>(remotes_.size())) {
                const std::wstring mpath = remote::ResolveRemoteToMountedLocalPath(
                    remotes_[static_cast<size_t>(pane.remote_idx)].name, full);
                if (!mpath.empty()) {
                    const std::wstring mdir = core::ParentDirectoryPath(mpath);
                    RequestLaunchLocalFile(mpath, mdir, force_runas);
                    return;
                }
            }
            const std::wstring ext_low = core::ToLowerFast(entry->extension);
            if (ext_low == L".exe" || ext_low == L".msi" || ext_low == L".bat" || ext_low == L".cmd") {
                status_toast_ = L"提示：多文件绿色软件建议先在「远端与挂载」中挂载为本地盘后运行";
                Render();
            }
            DownloadRemoteItem(pane.remote_idx, full, entry->name, entry->size_bytes, entry->modified_ft);
        }
        return;
    }
    if (entry->is_directory) {
        NavigatePane(active_tab_, pane_idx, full, true);
    } else {
        RequestLaunchLocalFile(full, pane.current_path, force_runas);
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
                // Capture the user's LIVE scroll position, focus & selected items right now (in case they scrolled
                // or renamed while background remote/local sync was in flight!)
                target_pane.saved_scroll_y = target_pane.scroll_y.target;
                target_pane.saved_focused_row = target_pane.focused_row;
                target_pane.CaptureSelectionForReload();
            }
            if (item.is_recycle_bin) {
                target_pane.ApplyRecycleBinItems(std::move(item.recycle_items), item.listing.elapsed_ms, item.generation);
            } else {
                target_pane.ApplyListing(std::move(item.listing), item.generation);
            }
            if (gen_match && !item.is_recycle_bin && !target_pane.IsRemote() &&
                !target_pane.is_search_view && !target_pane.current_path.empty()) {
                SchedulePaneFolderSizes(item.tab_idx, item.pane_idx);
            }
            if (gen_match && !target_pane.pending_select_names.empty()) {
                std::unordered_set<std::wstring> want_low;
                for (const auto& w : target_pane.pending_select_names) {
                    if (!w.empty()) want_low.insert(core::ToLowerFast(w));
                }
                target_pane.pending_select_names.clear();
                target_pane.EnsureUncollapsedForTargets(want_low);
                int first_vi = -1;
                std::fill(target_pane.selected.begin(), target_pane.selected.end(), static_cast<uint8_t>(0));
                for (size_t vi = 0; vi < target_pane.visible_indices.size(); ++vi) {
                    const auto& e = target_pane.entries[target_pane.visible_indices[vi]];
                    if (want_low.find(e.name_lower) != want_low.end()) {
                        target_pane.selected[vi] = 1;
                        if (first_vi < 0) first_vi = static_cast<int>(vi);
                    }
                }
                if (first_vi >= 0) {
                    target_pane.located_names_lower = std::move(want_low);
                    target_pane.locate_anim_start_ms = GetTickCount64();
                    target_pane.focused_row = first_vi;
                    target_pane.anchor_row = first_vi;
                    target_pane.pending_center_row = first_vi;
                } else {
                    target_pane.ClearLocatedHighlight();
                }
            }
            if (gen_match && target_pane.IsRemote()) {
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
        if (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
            const auto& ap = tabs_[static_cast<size_t>(active_tab_)].Active();
            if (!ap.located_names_lower.empty() && ap.locate_anim_start_ms > 0 &&
                (GetTickCount64() - ap.locate_anim_start_ms) < 2600) {
                RefreshPreviewForSelection();
                KickAnimation();
            }
        }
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

void BlinkWindow::ApplyRemoteMutations() {
    std::queue<RemotePaneMutation> q;
    std::queue<remote::RemoteEditSyncEvent> sync_q;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        std::swap(q, remote_mutation_queue_);
        std::swap(sync_q, remote_edit_sync_queue_);
    }
    bool changed = false;

    while (!sync_q.empty()) {
        auto ev = std::move(sync_q.front());
        sync_q.pop();

        int ridx = ev.remote_idx;
        const std::wstring want_peer = remote::RemotePeerKey(ev.profile);
        if (ridx < 0 || ridx >= static_cast<int>(remotes_.size()) ||
            remote::RemotePeerKey(remotes_[static_cast<size_t>(ridx)]) != want_peer) {
            ridx = -1;
            for (size_t i = 0; i < remotes_.size(); ++i) {
                if (remote::RemotePeerKey(remotes_[i]) == want_peer) {
                    ridx = static_cast<int>(i);
                    break;
                }
            }
        }

        if (!ev.ok) {
            status_toast_ = L"远端文件修改回写失败（" + ev.file_name + L"）：" + ev.error_message;
            if (ev.auth_failed && ridx >= 0 && opts_.is_primary_instance) {
                RequestRemoteAuthPrompt(ridx, active_tab_, -1, L"__BG_EDIT_SYNC__", ev.error_message);
            }
            changed = true;
            continue;
        }

        status_toast_ = L"已自动同步修改到远端：" + ev.file_name;
        const std::wstring full_norm = remote::NormalizeRemotePath(ev.remote_path);
        const size_t slash = full_norm.find_last_of(L'/');
        const std::wstring target_dir = (slash == std::wstring::npos || slash == 0)
            ? L"/"
            : full_norm.substr(0, slash);

        if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
            bool synced_cache = false;
            for (auto& ws : tabs_) {
                for (int p = 0; p < 2; ++p) {
                    auto& pane = ws.panes[p];
                    if (!IsPaneRemote(pane) || pane.remote_idx != ridx) continue;
                    if (remote::NormalizeRemotePath(pane.remote_dir) != target_dir) continue;

                    bool entry_updated = false;
                    std::wstring focused_name_lower;
                    if (pane.focused_row >= 0 &&
                        static_cast<size_t>(pane.focused_row) < pane.visible_indices.size()) {
                        focused_name_lower = pane.entries[pane.visible_indices[static_cast<size_t>(pane.focused_row)]].name_lower;
                    }
                    const float saved_scroll = pane.scroll_y.target;

                    for (size_t i = 0; i < pane.entries.size(); ++i) {
                        const std::wstring ep = (i < pane.entry_full_paths.size())
                            ? remote::NormalizeRemotePath(pane.entry_full_paths[i])
                            : remote::NormalizeRemotePath((target_dir == L"/" ? L"/" : target_dir + L"/") + pane.entries[i].name);
                        if (ep == full_norm) {
                            pane.entries[i].size_bytes = ev.synced_size_bytes;
                            if (ev.synced_modified_ft != 0) {
                                pane.entries[i].modified_ft = ev.synced_modified_ft;
                            }
                            if (!ev.local_path.empty()) {
                                pane.entries[i].is_saved_locally = true;
                            }
                            entry_updated = true;
                            break;
                        }
                    }

                    if (entry_updated) {
                        if (pane.sort_field == core::SortField::Size ||
                            pane.sort_field == core::SortField::Modified) {
                            core::SortEntries(pane.entries, pane.sort_field, pane.sort_asc);
                            pane.entry_full_paths.clear();
                            pane.entry_full_paths.reserve(pane.entries.size());
                            const std::wstring base = (target_dir == L"/") ? L"/" : (target_dir + L"/");
                            for (const auto& en : pane.entries) pane.entry_full_paths.push_back(base + en.name);
                        }
                        pane.RecomputeMaxEntrySize();
                        if (pane.sort_field == core::SortField::Size ||
                            pane.sort_field == core::SortField::Modified ||
                            pane.group_by == core::GroupByMode::FileSize ||
                            pane.group_by == core::GroupByMode::ModifiedDate) {
                            pane.RebuildVisible();
                            pane.scroll_y.Snap(std::max(0.0f, saved_scroll));
                            if (!focused_name_lower.empty()) {
                                for (size_t vi = 0; vi < pane.visible_indices.size(); ++vi) {
                                    if (pane.entries[pane.visible_indices[vi]].name_lower == focused_name_lower) {
                                        pane.focused_row = static_cast<int>(vi);
                                        pane.anchor_row = static_cast<int>(vi);
                                        break;
                                    }
                                }
                            }
                        }
                        if (!synced_cache) {
                            std::vector<remote::RemoteEntry> cache_list;
                            cache_list.reserve(pane.entries.size());
                            const std::wstring base = (target_dir == L"/") ? L"/" : (target_dir + L"/");
                            for (const auto& e : pane.entries) {
                                cache_list.push_back({e.name, base + e.name, e.is_directory, e.size_bytes, L"", e.modified_ft});
                            }
                            remote::SaveCachedRemoteDir(remotes_[static_cast<size_t>(ridx)], target_dir, cache_list);
                            synced_cache = true;
                        }
                    }
                }
            }
        }

        if (show_preview_pane_ && IsActivePaneRemote() &&
            remote::NormalizeRemotePath(preview_data_.full_path) == full_norm) {
            preview_data_.full_path.clear();
            preview_data_.kind = PreviewKind::Empty;
            RefreshPreviewForSelection();
        }
        changed = true;
    }
    while (!q.empty()) {
        auto m = std::move(q.front());
        q.pop();
        if (!m.toast.empty()) status_toast_ = m.toast;
        const std::wstring target_dir = remote::NormalizeRemotePath(m.remote_dir);
        RefreshExpandedSidebarNodesForRemoteDir(m.remote_idx, target_dir);
        bool synced_cache = false;

        for (auto& ws : tabs_) {
            for (int p = 0; p < 2; ++p) {
                auto& pane = ws.panes[p];
                if (!IsPaneRemote(pane) || pane.remote_idx != m.remote_idx) continue;
                if (remote::NormalizeRemotePath(pane.remote_dir) != target_dir) continue;

                const float saved_scroll = pane.scroll_y.target;
                const int saved_focus = pane.focused_row;

                if (m.kind == RemoteMutationKind::RemovePaths) {
                    std::unordered_set<std::wstring> drop;
                    for (const auto& rp : m.removed_paths) drop.insert(remote::NormalizeRemotePath(rp));
                    std::vector<core::FileEntry> kept_entries;
                    std::vector<std::wstring> kept_paths;
                    kept_entries.reserve(pane.entries.size());
                    kept_paths.reserve(pane.entries.size());
                    for (size_t i = 0; i < pane.entries.size(); ++i) {
                        const std::wstring ep = (i < pane.entry_full_paths.size())
                            ? remote::NormalizeRemotePath(pane.entry_full_paths[i])
                            : remote::NormalizeRemotePath((target_dir == L"/" ? L"/" : target_dir + L"/") + pane.entries[i].name);
                        if (drop.count(ep) > 0) continue;
                        kept_entries.push_back(std::move(pane.entries[i]));
                        kept_paths.push_back(std::move(ep));
                    }
                    pane.entries = std::move(kept_entries);
                    pane.entry_full_paths = std::move(kept_paths);
                } else if (m.kind == RemoteMutationKind::RenamePath) {
                    const std::wstring old_norm = remote::NormalizeRemotePath(m.old_path);
                    const std::wstring new_norm = remote::NormalizeRemotePath(m.new_path);
                    for (size_t i = 0; i < pane.entries.size(); ++i) {
                        const std::wstring ep = (i < pane.entry_full_paths.size())
                            ? remote::NormalizeRemotePath(pane.entry_full_paths[i])
                            : remote::NormalizeRemotePath((target_dir == L"/" ? L"/" : target_dir + L"/") + pane.entries[i].name);
                        if (ep == old_norm) {
                            auto& e = pane.entries[i];
                            e.name = m.new_name;
                            e.name_lower = core::ToLowerFast(m.new_name);
                            e.extension.clear();
                            if (!e.is_directory) {
                                const size_t dot = e.name_lower.find_last_of(L'.');
                                if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                                    e.extension = e.name_lower.substr(dot + 1);
                                }
                            }
                            e.category = core::ClassifyExtension(e.extension, e.is_directory);
                            break;
                        }
                    }
                    core::SortEntries(pane.entries, pane.sort_field, pane.sort_asc);
                    pane.entry_full_paths.clear();
                    pane.entry_full_paths.reserve(pane.entries.size());
                    const std::wstring base = (target_dir == L"/") ? L"/" : (target_dir + L"/");
                    for (const auto& e : pane.entries) pane.entry_full_paths.push_back(base + e.name);
                    (void)new_norm;
                } else if (m.kind == RemoteMutationKind::AddFolder || m.kind == RemoteMutationKind::AddFile) {
                    bool exists = false;
                    for (const auto& e : pane.entries) {
                        if (e.name == m.new_name) { exists = true; break; }
                    }
                    if (!exists) {
                        const bool is_dir = (m.kind == RemoteMutationKind::AddFolder);
                        core::FileEntry e;
                        e.name = m.new_name;
                        e.name_lower = core::ToLowerFast(m.new_name);
                        e.is_directory = is_dir;
                        if (!is_dir) {
                            const size_t dot = e.name_lower.find_last_of(L'.');
                            if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                                e.extension = e.name_lower.substr(dot + 1);
                            }
                        }
                        FILETIME now_ft{};
                        GetSystemTimeAsFileTime(&now_ft);
                        e.modified_ft = (static_cast<uint64_t>(now_ft.dwHighDateTime) << 32) | now_ft.dwLowDateTime;
                        e.size_bytes = is_dir ? 0 : m.new_size_bytes;
                        e.category = core::ClassifyExtension(e.extension, is_dir);
                        pane.entries.push_back(std::move(e));
                        core::SortEntries(pane.entries, pane.sort_field, pane.sort_asc);
                        pane.entry_full_paths.clear();
                        pane.entry_full_paths.reserve(pane.entries.size());
                        const std::wstring base = (target_dir == L"/") ? L"/" : (target_dir + L"/");
                        for (const auto& en : pane.entries) pane.entry_full_paths.push_back(base + en.name);
                    }
                }

                pane.RecomputeMaxEntrySize();
                if (m.highlight_new_item && !m.new_name.empty()) {
                    const std::wstring nl = core::ToLowerFast(m.new_name);
                    pane.EnsureUncollapsedForTargets({nl});
                }
                pane.RebuildVisible();
                if (m.highlight_new_item && !m.new_name.empty()) {
                    const std::wstring nl = core::ToLowerFast(m.new_name);
                    int found_vi = -1;
                    for (size_t vi = 0; vi < pane.visible_indices.size(); ++vi) {
                        if (pane.entries[pane.visible_indices[vi]].name_lower == nl) {
                            pane.selected[vi] = 1;
                            found_vi = static_cast<int>(vi);
                            break;
                        }
                    }
                    if (found_vi >= 0) {
                        pane.located_names_lower = {nl};
                        pane.locate_anim_start_ms = GetTickCount64();
                        pane.focused_row = found_vi;
                        pane.anchor_row = found_vi;
                        pane.pending_center_row = found_vi;
                        KickAnimation();
                    }
                } else if (m.kind == RemoteMutationKind::RenamePath && !m.new_name.empty()) {
                    const std::wstring nl = core::ToLowerFast(m.new_name);
                    int found_vi = -1;
                    for (size_t vi = 0; vi < pane.visible_indices.size(); ++vi) {
                        if (pane.entries[pane.visible_indices[vi]].name_lower == nl) {
                            pane.selected[vi] = 1;
                            found_vi = static_cast<int>(vi);
                            break;
                        }
                    }
                    if (found_vi >= 0) {
                        pane.focused_row = found_vi;
                        pane.anchor_row = found_vi;
                        pane.pending_center_row = found_vi;
                    } else {
                        pane.scroll_y.Snap(std::max(0.0f, saved_scroll));
                    }
                } else {
                    pane.scroll_y.Snap(std::max(0.0f, saved_scroll));
                    if (saved_focus >= 0 && !pane.visible_indices.empty()) {
                        pane.focused_row = std::clamp(saved_focus, 0, static_cast<int>(pane.visible_indices.size()) - 1);
                        pane.anchor_row = pane.focused_row;
                    }
                }
                if (!synced_cache && m.remote_idx >= 0 && m.remote_idx < static_cast<int>(remotes_.size())) {
                    std::vector<remote::RemoteEntry> cache_list;
                    cache_list.reserve(pane.entries.size());
                    const std::wstring base = (target_dir == L"/") ? L"/" : (target_dir + L"/");
                    for (const auto& e : pane.entries) {
                        cache_list.push_back({e.name, base + e.name, e.is_directory, e.size_bytes, L"", e.modified_ft});
                    }
                    remote::SaveCachedRemoteDir(remotes_[static_cast<size_t>(m.remote_idx)], target_dir, cache_list);
                    synced_cache = true;
                }
                changed = true;
            }
        }
        changed = true;
    }
    if (changed) Render();
}

void BlinkWindow::LoadIndexAsync() {
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::BackgroundUi, [this, target]() {
        const std::wstring idx_path = core::ResolveBestIndexPath();
        bool ok = false;
        uint32_t cnt = 0;
        {
            std::lock_guard<std::mutex> blk_lk(blk_index_mutex_);
            ok = blk_index_.Open(idx_path);
            cnt = blk_index_.NodeCount();
        }
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            index_status_text_ = ok
                ? (L"索引就绪 (" + std::to_wstring(cnt) + L" 项)")
                : L"未建索引 (点⚡建立)";
        }
        if (target && IsWindow(target)) PostMessageW(target, kMsgIndexReady, 2, 0);
    });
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
    const std::wstring self_exe = exe_buf;
    const std::wstring out_path = core::DefaultUserIndexPath();

    bool use_uac_mft = false;
    if (!is_elevated()) {
        const int ans = MessageBoxW(
            hwnd_,
            L"是否使用管理员权限启动 NTFS MFT 极速建索引？\n\n"
            L"• 是（推荐）：直接读取 NTFS 主文件表，全盘通常仅需 2～5 秒\n"
            L"• 否：普通权限极速遍历（跳过 WinSxS 等系统冗余目录，约 5～15 秒）\n"
            L"• 取消：暂不重建",
            L"Blink — 全盘索引构建方式",
            MB_YESNOCANCEL | MB_ICONQUESTION);
        if (ans == IDCANCEL) return;
        use_uac_mft = (ans == IDYES);
    }

    // CRITICAL: Release MapViewOfFile handle BEFORE replacing index.blk6 on disk!
    {
        std::lock_guard<std::mutex> blk_lk(blk_index_mutex_);
        blk_index_.Close();
    }
    index_building_ = true;
    index_status_text_ = use_uac_mft ? L"正在等待 MFT 极速建索引…" : L"正在建立全盘索引…";
    Render();

    HWND target = hwnd_;
    if (use_uac_mft) {
        const std::wstring params = L"--index-build --out \"" + out_path + L"\"";
        SHELLEXECUTEINFOW sei{sizeof(sei)};
        sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.hwnd = hwnd_;
        sei.lpVerb = L"runas";
        sei.lpFile = self_exe.c_str();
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
            const int target_p = ws.split_mode ? ws.active_pane : 0;
            if (pane.saved_remote_idx_before_search >= 0 &&
                pane.saved_remote_idx_before_search < static_cast<int>(remotes_.size())) {
                const int restore_r = pane.saved_remote_idx_before_search;
                const std::wstring restore_d = pane.saved_remote_dir_before_search;
                pane.saved_remote_idx_before_search = -1;
                pane.saved_remote_dir_before_search.clear();
                BrowseRemoteProfileInPane(active_tab_, target_p, restore_r, restore_d, false);
            } else if (IsPaneRemote(pane)) {
                BrowseRemoteProfileInPane(active_tab_, target_p, pane.remote_idx, pane.remote_dir, false);
            } else {
                NavigatePane(active_tab_, target_p, pane.current_path, false);
            }
        } else {
            Render();
        }
        return;
    }

    if (IsPaneRemote(pane)) {
        pane.saved_remote_idx_before_search = pane.remote_idx;
        pane.saved_remote_dir_before_search = pane.remote_dir;
        pane.remote_idx = -1;
        pane.remote_dir.clear();
    }

    core::BlkSearchResult res;
    bool idx_open = false;
    {
        std::lock_guard<std::mutex> blk_lk(blk_index_mutex_);
        if (!blk_index_.IsOpen()) {
            blk_index_.Open(core::ResolveBestIndexPath());
        }
        idx_open = blk_index_.IsOpen();
        if (idx_open) {
            core::BlkSearchQuery q;
            q.text = query;
            q.max_results = 400;
            res = blk_index_.Search(q, &pool_);
        }
    }
    if (!idx_open) {
        pane.is_search_view = true;
        pane.entries.clear();
        pane.entry_full_paths.clear();
        pane.visible_indices.clear();
        pane.selected.clear();
        pane.error_message = L"尚未生成 BLK6 索引，请点击工具栏 ⚡ 按钮一键建索引（或运行 BlinkIndexService --build-now）";
        Render();
        return;
    }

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

std::vector<std::pair<std::wstring, bool>> BlinkWindow::BuildSidebarPlaceToggles() const {
    static constexpr const wchar_t* kDefaults[] = {L"桌面", L"下载", L"文档", L"图片", L"音乐", L"视频", L"OneDrive", L"回收站"};
    std::vector<std::pair<std::wstring, bool>> out;
    for (const wchar_t* name : kDefaults) {
        out.push_back({name, !core::IsSidebarPlaceHidden(settings_, name)});
    }
    return out;
}

void BlinkWindow::PinActiveLocationToFavorites() {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    std::wstring pin_val;
    if (IsPaneRemote(pane)) {
        const auto& prof = remotes_[static_cast<size_t>(pane.remote_idx)];
        pin_val = EncodeRemotePin(prof.name, pane.remote_dir);
    } else if (!pane.current_path.empty() && !pane.is_search_view && !pane.IsRecycleBin()) {
        pin_val = pane.current_path;
    } else {
        return;
    }
    const std::wstring pl = core::ToLowerFast(pin_val);
    for (const auto& pf : settings_.pinned_folders) {
        if (core::ToLowerFast(pf) == pl) {
            status_toast_ = L"该位置已在快速访问收藏中";
            Render();
            return;
        }
    }
    if (settings_.pinned_folders.size() < 16) {
        settings_.pinned_folders.push_back(std::move(pin_val));
        core::SaveSettings(settings_);
        status_toast_ = L"已固定到快速访问收藏";
        Render();
    }
}

void BlinkWindow::OpenPinnedFavorite(int pin_idx, int tab_idx, int pane_idx) {
    if (pin_idx < 0 || pin_idx >= static_cast<int>(settings_.pinned_folders.size())) return;
    const std::wstring& pf = settings_.pinned_folders[static_cast<size_t>(pin_idx)];
    std::wstring rname, rdir;
    if (DecodeRemotePin(pf, rname, rdir)) {
        for (int i = 0; i < static_cast<int>(remotes_.size()); ++i) {
            if (remotes_[static_cast<size_t>(i)].name == rname) {
                BrowseRemoteProfileInPane(tab_idx, pane_idx, i, rdir);
                return;
            }
        }
        status_toast_ = L"未找到对应的远端连接：" + rname;
        Render();
        return;
    }
    NavigatePane(tab_idx, pane_idx, pf, true);
}

void BlinkWindow::AddRemoteConnection() {
    remote::RemoteProfile prof;
    if (!ShowAddRemoteConnectionDialog(hwnd_, prof, false, settings_.theme, palette_)) return;
    remotes_.push_back(prof);
    remote::SaveRemoteProfiles(remotes_);
    const int idx = static_cast<int>(remotes_.size()) - 1;
    BrowseRemoteProfile(idx, prof.remote_root);
}

void BlinkWindow::RequestRemoteAuthPrompt(int remote_idx, int tab_idx, int pane_idx,
                                          const std::wstring& remote_dir, const std::wstring& reason) {
    if (shutting_down_.load(std::memory_order_relaxed) || !hwnd_ || !IsWindow(hwnd_)) return;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        pending_auth_remote_idx_ = remote_idx;
        pending_auth_tab_idx_ = tab_idx;
        pending_auth_pane_idx_ = pane_idx;
        pending_auth_remote_dir_ = remote_dir;
        pending_auth_reason_ = reason;
    }
    PostMessageW(hwnd_, kMsgRemoteAuthPrompt, 0, 0);
}

void BlinkWindow::BrowseRemoteProfile(int remote_idx, const std::wstring& remote_dir) {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return;
    const auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p = ws.split_mode ? ws.active_pane : 0;
    BrowseRemoteProfileInPane(active_tab_, p, remote_idx, remote_dir);
}

void BlinkWindow::BrowseRemoteProfileInPane(int tab_idx, int pane_idx, int remote_idx, const std::wstring& remote_dir, bool push_history) {
    if (tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    if (pane_idx < 0 || pane_idx > 1) return;
    if (remote_idx < 0 || remote_idx >= static_cast<int>(remotes_.size())) return;
    if (IsInlineItemEditMode(edit_mode_) && inline_edit_tab_ == tab_idx && inline_edit_pane_ == pane_idx) {
        CommitEditOverlay(false);
    }
    auto& pane = tabs_[static_cast<size_t>(tab_idx)].panes[pane_idx];
    const int p = pane_idx;

    const auto prof = remotes_[static_cast<size_t>(remote_idx)];
    if (prof.protocol == remote::RemoteProtocol::Smb) {
        std::wstring unc, err;
        if (remote::SmbConnectShare(prof, unc, &err)) {
            NavigatePane(tab_idx, p, unc, push_history);
        } else {
            status_toast_ = err.empty() ? L"SMB 连接失败" : err;
            Render();
        }
        return;
    }

    const std::wstring norm_rdir = remote::NormalizeRemotePath(remote_dir);
    const bool same_remote_dir = (pane.remote_idx == remote_idx &&
                                  remote::NormalizeRemotePath(pane.remote_dir) == norm_rdir);
    if (same_remote_dir) {
        pane.preserve_scroll_next_load = true;
        pane.saved_scroll_y = pane.scroll_y.target;
        pane.saved_focused_row = pane.focused_row;
    } else {
        pane.preserve_scroll_next_load = false;
        const std::wstring skey = core::MakeRemoteViewScopeKey(remote::RemotePeerKey(prof), norm_rdir);
        const auto vprefs = core::ResolveFolderViewPrefs(settings_, skey, false);
        pane.view_mode = vprefs.view_mode;
        pane.sort_field = vprefs.sort_field;
        pane.sort_asc = vprefs.sort_asc;
        pane.group_by = vprefs.group_by;
    }
    pane.remote_idx = remote_idx;
    pane.remote_dir = norm_rdir;
    pane.saved_remote_idx_before_search = -1;
    pane.saved_remote_dir_before_search.clear();
    if (push_history) {
        pane.PushHistory(EncodeRemoteHistory(remote_idx, pane.remote_dir));
    }
    remote_states_[remote_idx] = remote::RemoteConnState::Syncing;
    if (tab_idx == active_tab_) SyncPaneWatchers();

    pane.current_path = remote::FormatRemoteLocationUri(prof, pane.remote_dir);
    pane.is_search_view = false;
    pane.error_message.clear();
    pane.load_generation++;
    const uint64_t gen = pane.load_generation;
    const int t = tab_idx;
    const std::wstring dir_copy = pane.remote_dir;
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
            e.modified_ft = re.modified_ft;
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
        pane.is_loading = !(same_remote_dir && !pane.entries.empty());
    }
    if (core::IsFullLogEnabled()) {
        core::LogLine(L"REMOTE", L"BrowseRemoteProfileInPane UI start name=" + prof.name +
            L" proto=" + (prof.protocol == remote::RemoteProtocol::Sftp ? L"SFTP" : L"WebDAV") +
            L" dir=" + dir_copy + L" gen=" + std::to_wstring(gen) +
            L" had_cache=" + (had_cache ? L"1" : L"0") +
            L" cached_cnt=" + std::to_wstring(cached_entries.size()));
    }
    Render();

    pool_.Post(core::TaskLane::HeavyIo, [this, target, t, p, gen, prof, dir_copy, had_cache, remote_idx]() {
        const ULONGLONG list_t0 = GetTickCount64();
        if (core::IsFullLogEnabled()) {
            core::SetLastRemoteOp(L"RemoteList " + prof.name + L" " + dir_copy);
            core::LogLine(L"REMOTE", L"Worker HeavyIo RemoteList start name=" + prof.name +
                L" dir=" + dir_copy + L" gen=" + std::to_wstring(gen));
        }
        remote::RemoteProfile eff_prof = prof;
        auto res = remote::RemoteList(eff_prof, dir_copy);

        // Seamless DHCP IP/port self-healing: if a device_id-tagged peer changed IP, probe LAN and retry once!
        if (!res.ok && res.disconnected && !res.auth_failed && !eff_prof.device_id.empty()) {
            const auto quick_peers = remote::DiscoverLanPeers(480);
            for (const auto& qp : quick_peers) {
                if (!qp.device_id.empty() && qp.device_id == eff_prof.device_id) {
                    remote::RemoteProfile healed = eff_prof;
                    const bool want_sftp = (healed.protocol == remote::RemoteProtocol::Sftp)
                        ? (qp.sftp_enabled || !qp.webdav_enabled)
                        : (!qp.webdav_enabled && qp.sftp_enabled);
                    const uint16_t np = want_sftp ? (qp.sftp_port ? qp.sftp_port : 2222) : qp.port;
                    std::wstring dav_suf;
                    if (healed.protocol == remote::RemoteProtocol::WebDav) {
                        const auto old_ep = remote::ResolveWebDavEndpoint(healed);
                        if (old_ep.ok && old_ep.base_path != L"/") dav_suf = old_ep.base_path;
                    }
                    const std::wstring nep = want_sftp
                        ? qp.ip
                        : (L"http://" + qp.ip + L":" + std::to_wstring(np) + dav_suf);
                    if (nep != healed.endpoint || np != healed.port) {
                        const std::wstring old_ck = remote::CredentialKeyForProfile(healed);
                        if (healed.password.empty()) healed.password = remote::LoadRemoteCredential(old_ck);
                        healed.protocol = want_sftp ? remote::RemoteProtocol::Sftp : remote::RemoteProtocol::WebDav;
                        healed.endpoint = nep;
                        healed.port = np;
                        healed.allow_http = !want_sftp;
                        const std::wstring new_ck = remote::CredentialKeyForProfile(healed);
                        if (new_ck != old_ck) {
                            if (!healed.password.empty()) remote::SaveRemoteCredential(new_ck, healed.username, healed.password);
                            remote::DeleteRemoteCredential(old_ck);
                        }
                        remote::MigrateCachedProfileDirs(eff_prof, healed);
                        remote::MigrateSavedRemotePeer(eff_prof, healed);
                        eff_prof = healed;
                        res = remote::RemoteList(eff_prof, dir_copy);
                        if (res.ok) {
                            std::lock_guard<std::mutex> lock(data_mutex_);
                            if (remote_idx >= 0 && remote_idx < static_cast<int>(remotes_.size()) &&
                                remotes_[static_cast<size_t>(remote_idx)].device_id == eff_prof.device_id) {
                                remotes_[static_cast<size_t>(remote_idx)] = eff_prof;
                                remote::SaveRemoteProfiles(remotes_);
                            }
                            transfer_result_toast_ = L"设备 IP 已变更，已自动迁移重连：" + eff_prof.name;
                            PostMessageW(target, kMsgTransferDone, 1, 0);
                        }
                    }
                    break;
                }
            }
        }

        if (core::IsFullLogEnabled()) {
            core::LogLine(L"REMOTE", L"Worker HeavyIo RemoteList done name=" + eff_prof.name +
                L" dir=" + dir_copy + L" ok=" + (res.ok ? L"1" : L"0") +
                L" entries=" + std::to_wstring(res.entries.size()) +
                L" status=" + std::to_wstring(res.status_code) +
                L" disconn=" + (res.disconnected ? L"1" : L"0") +
                L" dt=" + std::to_wstring(GetTickCount64() - list_t0) + L"ms msg=" + res.message);
        }
        if (!res.ok && res.disconnected && !res.auth_failed && had_cache) {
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
        if (!res.ok && res.auth_failed) {
            RequestRemoteAuthPrompt(remote_idx, t, p, dir_copy, res.message);
        }
        core::DirectoryListing listing;
        listing.path = dir_copy;
        if (!res.ok) {
            listing.error_message = res.message;
        } else {
            std::wstring saved_probe;
            for (const auto& re : res.entries) {
                core::FileEntry e;
                e.name = re.name;
                e.name_lower = core::ToLowerFast(re.name);
                e.is_directory = re.is_directory;
                e.size_bytes = re.size_bytes;
                e.modified_ft = re.modified_ft;
                if (!e.is_directory) {
                    const size_t dot = e.name_lower.find_last_of(L'.');
                    if (dot != std::wstring::npos && dot > 0 && dot + 1 < e.name_lower.size()) {
                        e.extension = e.name_lower.substr(dot + 1);
                    }
                    e.is_saved_locally = remote::ResolveVerifiedSavedRemoteFile(
                        eff_prof, re.remote_path, re.size_bytes, re.modified_ft, saved_probe);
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

std::vector<RemoteTransferItem> BlinkWindow::SelectedRemoteItemsOfPane(const FilePane& pane) const {
    std::vector<RemoteTransferItem> out;
    if (!IsPaneRemote(pane)) return out;
    for (size_t v = 0; v < pane.selected.size() && v < pane.visible_indices.size(); ++v) {
        if (!pane.selected[v]) continue;
        const auto* e = pane.EntryAtVisible(static_cast<int>(v));
        const std::wstring rp = pane.FullPathAtVisible(static_cast<int>(v));
        if (e && !rp.empty()) {
            out.push_back({e->name, rp, e->is_directory, e->size_bytes, e->modified_ft});
        }
    }
    if (out.empty() && pane.focused_row >= 0) {
        const auto* e = pane.EntryAtVisible(pane.focused_row);
        const std::wstring rp = pane.FullPathAtVisible(pane.focused_row);
        if (e && !rp.empty()) {
            out.push_back({e->name, rp, e->is_directory, e->size_bytes, e->modified_ft});
        }
    }
    return out;
}

void BlinkWindow::MarkRemoteFileSavedInOpenPanes(int remote_idx, const std::wstring& remote_path) {
    const std::wstring target_norm = remote::NormalizeRemotePath(remote_path);
    for (auto& ws : tabs_) {
        for (int p = 0; p < 2; ++p) {
            auto& pane = ws.panes[p];
            if (!IsPaneRemote(pane) || pane.remote_idx != remote_idx) continue;
            for (size_t i = 0; i < pane.entries.size() && i < pane.entry_full_paths.size(); ++i) {
                if (remote::NormalizeRemotePath(pane.entry_full_paths[i]) == target_norm) {
                    pane.entries[i].is_saved_locally = true;
                }
            }
        }
    }
}

void BlinkWindow::DownloadRemoteItem(int remote_idx, const std::wstring& remote_path,
                                     const std::wstring& file_name, uint64_t known_size,
                                     uint64_t known_modified_ft) {
    if (remote_idx < 0 || remote_idx >= static_cast<int>(remotes_.size())) return;
    const auto prof = remotes_[static_cast<size_t>(remote_idx)];
    const std::wstring cache_dir = core::ResolveRemoteFileCacheDir(settings_);

    // Tier 0: Already actively watched remote edit session -> never overwrite in-flight user edits!
    std::wstring active_edit_local;
    if (remote::TryGetActiveWatchedRemoteEditPath(prof, remote_path, active_edit_local)) {
        MarkRemoteFileSavedInOpenPanes(remote_idx, remote_path);
        remote::WatchOpenedRemoteFile(remote_idx, prof, remote_path, file_name, active_edit_local);
        remote::TriggerImmediateRemoteEditSync();
        RequestLaunchLocalFile(active_edit_local, core::ParentDirectoryPath(active_edit_local), false);
        return;
    }

    // Tier 1: Verified local saved copy in RemoteSavedRegistry -> 0-network instant open + live write-back watch!
    std::wstring verified_local;
    if (remote::ResolveVerifiedSavedRemoteFile(prof, remote_path, known_size, known_modified_ft, verified_local)) {
        std::wstring launch_local = verified_local;
        const std::wstring ver_low = core::ToLowerFast(core::NormalizeDirectoryPath(verified_local));
        const std::wstring cdir_low = core::ToLowerFast(core::NormalizeDirectoryPath(cache_dir));
        const std::wstring pdir_low = core::ToLowerFast(core::NormalizeDirectoryPath(remote::GetRemotePreviewCacheDir()));
        const bool inside_blink_workspace =
            (!cdir_low.empty() && ver_low.starts_with(cdir_low + L"\\")) ||
            (!pdir_low.empty() && ver_low.starts_with(pdir_low + L"\\"));
        if (!inside_blink_workspace) {
            // Verified copy came from explicit "Save As / Download To" in a user folder (e.g. Desktop):
            // stage an isolated 0-network working copy with authentic filename so remote edits never
            // mutate the user's separate local backup copy (and vice versa).
            const std::wstring staged = remote::BuildRemoteEditLocalPath(cache_dir, prof, remote_path, file_name);
            if (CopyFileW(verified_local.c_str(), staged.c_str(), FALSE)) {
                remote::RegisterSavedRemoteFile(prof, remote_path, known_size, known_modified_ft, staged);
                launch_local = staged;
            }
        }
        MarkRemoteFileSavedInOpenPanes(remote_idx, remote_path);
        remote::WatchOpenedRemoteFile(remote_idx, prof, remote_path, file_name, launch_local);
        const std::wstring work_dir = core::ParentDirectoryPath(launch_local);
        RequestLaunchLocalFile(launch_local, work_dir, false);
        return;
    }

    // Tier 2: Unsaved small files (<= remote_cache_max_mb, default 20 MB) -> stage with real filename, watch & open
    const uint64_t auto_save_max_bytes =
        static_cast<uint64_t>(std::clamp(settings_.remote_cache_max_mb, 1, 500)) * 1024ULL * 1024ULL;
    const bool is_stream_media = remote::IsStreamableMediaExtension(file_name);
    const bool should_auto_save = (known_size > 0 && known_size <= auto_save_max_bytes) ||
                                  (known_size == 0 && !is_stream_media);

    // Tier 3: Unsaved large audio/video (> max_mb) -> instant chunk-streaming via WinFsp or local HTTP Range proxy
    if (!should_auto_save && is_stream_media) {
        if (remote::IsWinFspAvailable()) {
            const std::wstring vfs_path = remote::RegisterWinFspVirtualFile(prof, remote_path, file_name, known_size);
            if (!vfs_path.empty()) {
                ShellExecuteW(hwnd_, nullptr, vfs_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                status_toast_ = L"已通过虚拟流式挂载直接播放：" + file_name;
                Render();
                return;
            }
        }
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

    std::wstring local_path;
    if (should_auto_save) {
        local_path = remote::BuildRemoteEditLocalPath(cache_dir, prof, remote_path, file_name);
    } else {
        // Tier 4: Unsaved large non-streaming files (> max_mb) -> stage in preview workspace with authentic filename
        // and still attach live write-back watcher so editing large PSD/PPTX/DOCX/ZIP files syncs back too!
        local_path = remote::BuildRemoteEditLocalPath(
            remote::GetRemotePreviewCacheDir(), prof, remote_path, file_name);
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(local_path.c_str(), GetFileExInfoStandard, &fad) &&
            (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const uint64_t disk_sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            const uint64_t disk_ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                     fad.ftLastWriteTime.dwLowDateTime;
            if (known_size > 0 && disk_sz == known_size &&
                (known_modified_ft == 0 ||
                 (disk_ft >= known_modified_ft ? (disk_ft - known_modified_ft) : (known_modified_ft - disk_ft)) <= 20000000ULL)) {
                remote::WatchOpenedRemoteFile(remote_idx, prof, remote_path, file_name, local_path);
                RequestLaunchLocalFile(local_path, core::ParentDirectoryPath(local_path), false);
                return;
            }
        }
    }

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(known_size, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = (should_auto_save ? L"正在保存并打开 " : L"正在拉取打开 ") + file_name + L"…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, remote_idx, prof, remote_path, local_path,
                                        file_name, known_size, known_modified_ft, should_auto_save]() {
        const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto prog = [this](uint64_t done, uint64_t total) -> bool {
            transfer_done_bytes_.store(done, std::memory_order_relaxed);
            if (total > 0) transfer_total_bytes_.store(total, std::memory_order_relaxed);
            return !transfer_cancel_.load(std::memory_order_relaxed);
        };
        const auto r = remote::RemoteDownload(prof, remote_path, local_path, prog);
        std::wstring toast;
        if (r.ok) {
            if (should_auto_save) {
                remote::RegisterSavedRemoteFile(prof, remote_path, known_size, known_modified_ft, local_path);
            } else {
                remote::PruneRemotePreviewCache(256ULL * 1024ULL * 1024ULL);
            }
            // Attach live write-back watcher BEFORE launching editor so every Ctrl+S & atomic rename syncs back!
            remote::WatchOpenedRemoteFile(remote_idx, prof, remote_path, file_name, local_path);
            const std::wstring work_dir = core::ParentDirectoryPath(local_path);
            if (target && IsWindow(target) && ops::TryAcquireSingleFlightLaunch(local_path, 8000)) {
                {
                    std::lock_guard<std::mutex> lk(data_mutex_);
                    pending_shell_launches_.push({local_path, work_dir, false});
                }
                PostMessageW(target, kMsgDeferredShellLaunch, 0, 0);
            }
            toast = should_auto_save
                ? (L"已打开远端文件（保存后将自动同步回远端）：" + file_name)
                : (L"已打开远端大文件（保存后将自动同步回远端）：" + file_name);
        } else {
            if (r.auth_failed) RequestRemoteAuthPrompt(remote_idx, active_tab_, -1, L"", r.message);
            toast = r.message.empty() ? L"远端文件下载失败" : r.message;
        }
        if (SUCCEEDED(hr_com)) CoUninitialize();
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, should_auto_save && r.ok ? 0 : 2, 0);
    });
}

void BlinkWindow::DownloadSelectedRemoteItemTo() {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (!IsPaneRemote(pane)) return;
    if (transfer_active_) { status_toast_ = L"当前已有传输任务正在进行，请稍候…"; Render(); return; }
    auto items = SelectedRemoteItemsOfPane(pane);
    if (items.empty()) return;

    const auto prof = remotes_[static_cast<size_t>(pane.remote_idx)];
    if (items.size() > 1 || items[0].is_directory) {
        std::wstring dest_dir;
        if (!ShowBlinkFolderPicker(hwnd_, settings_.theme, palette_, dest_dir, L"选择下载保存目录") || dest_dir.empty()) {
            return;
        }
        StartRemoteToLocalTransfer(prof, std::move(items), std::move(dest_dir), false);
        return;
    }

    const int save_ridx = pane.remote_idx;
    const std::wstring remote_path = items[0].remote_path;
    const std::wstring fname = items[0].name;
    const uint64_t fsize = items[0].size_bytes;
    const uint64_t fmod_ft = items[0].modified_ft;

    wchar_t save_buf[MAX_PATH * 2]{};
    wcsncpy_s(save_buf, fname.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = save_buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(save_buf));
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&ofn)) return;

    const std::wstring local_path(save_buf);
    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(fsize, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = L"正在下载 " + fname;
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, save_ridx, prof, remote_path, local_path, fname, fsize, fmod_ft]() {
        auto prog = [this](uint64_t done, uint64_t total) -> bool {
            transfer_done_bytes_.store(done, std::memory_order_relaxed);
            if (total > 0) transfer_total_bytes_.store(total, std::memory_order_relaxed);
            return !transfer_cancel_.load(std::memory_order_relaxed);
        };
        const auto r = remote::RemoteDownload(prof, remote_path, local_path, prog);
        if (r.ok) {
            remote::RegisterSavedRemoteFile(prof, remote_path, fsize, fmod_ft, local_path);
        }
        std::wstring toast = r.ok ? (L"已保存到本地：" + fname)
                                  : (r.message.empty() ? L"远端下载失败" : r.message);
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        (void)save_ridx;
        PostMessageW(target, kMsgTransferDone, r.ok ? 0 : 2, 0);
    });
}

void BlinkWindow::PickAndUploadRemoteFiles() {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (!IsPaneRemote(pane)) return;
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
    UploadLocalFilesToRemote(std::move(files), pane.remote_dir, pane.remote_idx, false);
}

void BlinkWindow::UploadLocalFilesToRemote(std::vector<std::wstring> local_files, std::wstring target_remote_dir,
                                           int target_remote_idx, bool delete_source_after) {
    if (local_files.empty()) return;
    int ridx = target_remote_idx;
    if (ridx < 0) {
        const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
        ridx = pane.remote_idx;
    }
    if (ridx < 0 || ridx >= static_cast<int>(remotes_.size())) return;
    if (transfer_active_) { status_toast_ = L"当前已有传输任务正在进行，请稍候…"; Render(); return; }

    auto sum_local_bytes = [](const std::vector<std::wstring>& roots) -> uint64_t {
        uint64_t sum = 0;
        std::function<void(const std::wstring&)> walk = [&](const std::wstring& p) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) return;
            if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                sum += (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                return;
            }
            if ((fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return;
            std::wstring clean = p;
            while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) clean.pop_back();
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((clean + L"\\*").c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) return;
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                walk(core::JoinPath(clean, fd.cFileName));
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        };
        for (const auto& r : roots) walk(r);
        return sum;
    };

    const std::wstring base_dir = remote::NormalizeRemotePath(target_remote_dir);
    const uint64_t total_bytes = sum_local_bytes(local_files);
    const auto prof = remotes_[static_cast<size_t>(ridx)];

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(total_bytes, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = (delete_source_after ? L"正在移动到远端 (" : L"正在上传 ") +
                      std::to_wstring(local_files.size()) + (delete_source_after ? L" 项)" : L" 项");
    status_toast_ = transfer_label_;
    if (delete_source_after && !local_files.empty()) {
        folder_size_cache_.InvalidatePathAndAncestors(core::ParentDirectoryPath(local_files[0]));
    }
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, ridx, base_dir, prof,
                                        orig_sources = std::move(local_files),
                                        delete_source_after]() {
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
        bool auth_err = false;
        std::wstring last_err;
        auto get_dir_entries = [&](const std::wstring& rdir, bool& list_ok) -> std::unordered_map<std::wstring, remote::RemoteEntry>& {
            const std::wstring nd = remote::NormalizeRemotePath(rdir);
            auto it = dir_map.find(nd);
            if (it != dir_map.end()) { list_ok = true; return it->second; }
            auto& mp = dir_map[nd];
            const auto listed = remote::RemoteList(prof, nd, true);
            if (listed.ok) {
                list_ok = true;
                for (const auto& re : listed.entries) mp[norm_key(re.name)] = re;
            } else if (listed.not_found) {
                list_ok = true;
            } else {
                list_ok = false;
                if (listed.auth_failed) auth_err = true;
                last_err = listed.message.empty() ? L"读取远端目标目录失败" : listed.message;
            }
            return mp;
        };

        bool has_sticky_file = false, has_sticky_dir = false, has_sticky_mm = false;
        ops::ConflictAction sticky_file = ops::ConflictAction::Cancel;
        ops::ConflictAction sticky_dir = ops::ConflictAction::Cancel;
        ops::ConflictAction sticky_mm = ops::ConflictAction::Cancel;

        uint64_t done_prev = 0;
        size_t ok_files = 0;
        size_t ok_dirs = 0;
        size_t skipped_cnt = 0;
        bool cancelled = false;

        std::function<bool(const std::wstring&, const std::wstring&, const std::wstring&, SubPolicy)> upload_node =
            [&](const std::wstring& local_p, const std::wstring& r_parent, const std::wstring& leaf, SubPolicy fpol) -> bool {
                if (transfer_cancel_.load(std::memory_order_relaxed)) {
                    cancelled = true;
                    last_err = L"上传已取消";
                    return false;
                }
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (!GetFileAttributesExW(local_p.c_str(), GetFileExInfoStandard, &fad)) {
                    last_err = L"读取本地源路径失败：" + leaf;
                    return false;
                }
                const bool src_is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const uint64_t src_sz = src_is_dir
                    ? 0ULL
                    : ((static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow);
                const uint64_t src_ft = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                        fad.ftLastWriteTime.dwLowDateTime;

                bool list_ok = true;
                auto& siblings = get_dir_entries(r_parent, list_ok);
                if (!list_ok) return false;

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
                                ck, delete_source_after, leaf, local_p,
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
                                ck, delete_source_after, leaf, local_p,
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
                                ck, delete_source_after, leaf, local_p,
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

                    if (act == ops::ConflictAction::Cancel) {
                        cancelled = true;
                        last_err = L"上传已取消";
                        return false;
                    }
                    if (act == ops::ConflictAction::Skip) {
                        ++skipped_cnt;
                        return true;
                    }
                    if (act == ops::ConflictAction::KeepBoth) {
                        const std::wstring alt = suggest_alt();
                        return upload_node(local_p, r_parent, alt, fpol);
                    }
                    if (ck == ops::ConflictKind::TypeMismatchFileOverDir ||
                        ck == ops::ConflictKind::TypeMismatchDirOverFile) {
                        const auto dr = remote::RemoteDeleteRecursive(prof, dst_r, ex.is_directory);
                        if (!dr.ok) {
                            if (dr.auth_failed) auth_err = true;
                            last_err = dr.message.empty() ? L"无法替换远端同名冲突项" : dr.message;
                            return false;
                        }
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
                        const auto mr = remote::RemoteMakeDir(prof, dst_r);
                        if (!mr.ok) {
                            if (mr.auth_failed) auth_err = true;
                            last_err = mr.message.empty() ? (L"无法创建远端文件夹：" + leaf) : mr.message;
                            return false;
                        }
                        siblings[norm_key(leaf)] = {leaf, dst_r, true, 0, L"", src_ft};
                        dir_map[remote::NormalizeRemotePath(dst_r)] = {};
                    }
                    ++ok_dirs;

                    std::wstring cleaned = local_p;
                    while (cleaned.size() > 3 && (cleaned.back() == L'\\' || cleaned.back() == L'/')) cleaned.pop_back();
                    WIN32_FIND_DATAW fd{};
                    HANDLE h = FindFirstFileW((cleaned + L"\\*").c_str(), &fd);
                    bool any_child_skipped = false;
                    if (h != INVALID_HANDLE_VALUE) {
                        std::vector<std::wstring> cnames;
                        do {
                            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                            cnames.emplace_back(fd.cFileName);
                        } while (FindNextFileW(h, &fd));
                        FindClose(h);
                        for (const auto& cn : cnames) {
                            const size_t sk_before = skipped_cnt;
                            if (!upload_node(core::JoinPath(cleaned, cn), dst_r, cn, next_pol)) {
                                return false;
                            }
                            if (skipped_cnt > sk_before) any_child_skipped = true;
                        }
                    }
                    if (delete_source_after && !any_child_skipped) {
                        SetFileAttributesW(cleaned.c_str(), FILE_ATTRIBUTE_NORMAL);
                        RemoveDirectoryW(cleaned.c_str());
                    }
                    return true;
                }

                auto prog = [this, done_prev](uint64_t done, uint64_t) -> bool {
                    transfer_done_bytes_.store(done_prev + done, std::memory_order_relaxed);
                    return !transfer_cancel_.load(std::memory_order_relaxed);
                };
                const auto r = remote::RemoteUpload(prof, local_p, dst_r, prog, allow_ow);
                if (!r.ok) {
                    if (r.auth_failed) auth_err = true;
                    last_err = r.message.empty() ? L"远端上传失败" : r.message;
                    return false;
                }
                if (allow_ow) {
                    remote::RemoveSavedRemoteFile(prof, dst_r);
                }
                siblings[norm_key(leaf)] = {leaf, dst_r, false, src_sz, L"", src_ft};
                ++ok_files;
                done_prev += src_sz;
                transfer_done_bytes_.store(done_prev, std::memory_order_relaxed);

                if (delete_source_after) {
                    SetFileAttributesW(local_p.c_str(), FILE_ATTRIBUTE_NORMAL);
                    DeleteFileW(local_p.c_str());
                }
                return true;
            };

        bool all_ok = true;
        for (const auto& f : orig_sources) {
            std::wstring cleaned = f;
            while (cleaned.size() > 3 && (cleaned.back() == L'\\' || cleaned.back() == L'/')) cleaned.pop_back();
            const size_t sep = cleaned.find_last_of(L"\\/");
            const std::wstring leaf = (sep != std::wstring::npos) ? cleaned.substr(sep + 1) : cleaned;
            if (!upload_node(cleaned, base_dir, leaf, SubPolicy::Prompt)) {
                all_ok = false;
                break;
            }
        }

        if (auth_err) {
            RequestRemoteAuthPrompt(ridx, active_tab_, -1, base_dir, last_err);
        }
        remote::RemoveCachedProfileDirs(prof);

        std::wstring toast;
        if (all_ok) {
            if (ok_files == 0 && ok_dirs == 0 && skipped_cnt > 0) {
                toast = L"已跳过全部冲突项（共 " + std::to_wstring(skipped_cnt) + L" 项）";
            } else {
                toast = (delete_source_after ? L"已移动到远端 (" : L"上传完成 (") +
                        std::to_wstring(ok_files) + L" 个文件" +
                        (ok_dirs > 0 ? (L" · " + std::to_wstring(ok_dirs) + L" 个文件夹") : L"") +
                        (skipped_cnt > 0 ? (L"，已跳过 " + std::to_wstring(skipped_cnt) + L" 项)") : L")");
            }
        } else if (cancelled) {
            toast = L"上传已取消";
        } else {
            toast = last_err.empty() ? L"远端上传未全部完成" : last_err;
        }
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::StartRemoteToLocalTransfer(const remote::RemoteProfile& prof, std::vector<RemoteTransferItem> items,
                                             std::wstring local_dest_dir, bool delete_source_after) {
    if (items.empty() || local_dest_dir.empty()) return;
    if (transfer_active_) { status_toast_ = L"当前已有传输任务正在进行，请稍候…"; Render(); return; }

    uint64_t est_bytes = 0;
    for (const auto& it : items) est_bytes += it.size_bytes;

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(est_bytes, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    folder_size_cache_.InvalidatePathAndAncestors(local_dest_dir);
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        pending_sidebar_refresh_local_ = local_dest_dir;
    }
    transfer_label_ = (delete_source_after ? L"正在从远端移动 " : L"正在从远端复制 ") +
                      std::to_wstring(items.size()) + L" 项…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, items = std::move(items),
                                        local_dest_dir = std::move(local_dest_dir),
                                        delete_source_after]() {
        enum class SubPolicy : uint8_t { Prompt = 0, OverwriteAll, SkipAll };
        bool has_sticky_file = false, has_sticky_dir = false, has_sticky_mm = false;
        ops::ConflictAction sticky_file = ops::ConflictAction::Cancel;
        ops::ConflictAction sticky_dir = ops::ConflictAction::Cancel;
        ops::ConflictAction sticky_mm = ops::ConflictAction::Cancel;

        uint64_t done_prev = 0;
        size_t ok_items = 0;
        size_t skipped_cnt = 0;
        bool cancelled = false;
        std::wstring last_err;

        auto remove_local_target = [](const std::wstring& p) -> bool {
            const DWORD a = GetFileAttributesW(p.c_str());
            if (a == INVALID_FILE_ATTRIBUTES) return true;
            if ((a & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                return DeleteFileW(p.c_str()) != FALSE;
            }
            return ops::DeletePathsPermanently(nullptr, {p}, true).ok;
        };

        std::function<bool(const std::wstring&, const std::wstring&, const std::wstring&, bool, uint64_t, uint64_t, SubPolicy)> download_node =
            [&](const std::wstring& rpath, const std::wstring& l_parent, const std::wstring& leaf,
                bool src_is_dir, uint64_t fsz, uint64_t mod_ft, SubPolicy fpol) -> bool {
                if (transfer_cancel_.load(std::memory_order_relaxed)) {
                    cancelled = true;
                    last_err = L"传输已取消";
                    return false;
                }

                std::wstring lpath = core::JoinPath(l_parent, leaf);
                WIN32_FILE_ATTRIBUTE_DATA dst_fad{};
                const bool dst_exists = GetFileAttributesExW(lpath.c_str(), GetFileExInfoStandard, &dst_fad) != FALSE;
                SubPolicy next_pol = fpol;
                bool allow_ow = false;

                if (dst_exists) {
                    const bool dst_is_dir = (dst_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    const uint64_t dst_sz = dst_is_dir
                        ? 0ULL
                        : ((static_cast<uint64_t>(dst_fad.nFileSizeHigh) << 32) | dst_fad.nFileSizeLow);
                    const uint64_t dst_ft = (static_cast<uint64_t>(dst_fad.ftLastWriteTime.dwHighDateTime) << 32) |
                                            dst_fad.ftLastWriteTime.dwLowDateTime;

                    ops::ConflictKind ck = ops::ConflictKind::FileOverwrite;
                    if (!src_is_dir && !dst_is_dir) ck = ops::ConflictKind::FileOverwrite;
                    else if (src_is_dir && dst_is_dir) ck = ops::ConflictKind::FolderMerge;
                    else if (!src_is_dir && dst_is_dir) ck = ops::ConflictKind::TypeMismatchFileOverDir;
                    else ck = ops::ConflictKind::TypeMismatchDirOverFile;

                    auto suggest_alt = [&]() {
                        return ops::ResolveUniqueChildItemName(leaf, src_is_dir, [&](const std::wstring& cand) {
                            return GetFileAttributesW(core::JoinPath(l_parent, cand).c_str()) != INVALID_FILE_ATTRIBUTES;
                        });
                    };

                    ops::ConflictAction act = ops::ConflictAction::Cancel;
                    if (ck == ops::ConflictKind::FileOverwrite) {
                        if (fpol == SubPolicy::OverwriteAll) act = ops::ConflictAction::OverwriteOrMerge;
                        else if (fpol == SubPolicy::SkipAll) act = ops::ConflictAction::Skip;
                        else if (has_sticky_file) act = sticky_file;
                        else {
                            ops::TransferConflictInfo info{
                                ck, delete_source_after, leaf,
                                remote::FormatRemoteLocationUri(prof, rpath), lpath,
                                fsz, dst_sz, mod_ft, dst_ft, suggest_alt()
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
                                ck, delete_source_after, leaf,
                                remote::FormatRemoteLocationUri(prof, rpath), lpath,
                                0, 0, mod_ft, dst_ft, suggest_alt()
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
                                ck, delete_source_after, leaf,
                                remote::FormatRemoteLocationUri(prof, rpath), lpath,
                                fsz, dst_sz, mod_ft, dst_ft, suggest_alt()
                            };
                            const auto cr = PromptTransferConflictFromWorker(info);
                            act = cr.action;
                            if (cr.apply_to_all && act != ops::ConflictAction::Cancel) {
                                has_sticky_mm = true; sticky_mm = act;
                            }
                        }
                    }

                    if (act == ops::ConflictAction::Cancel) {
                        cancelled = true;
                        last_err = L"传输已取消";
                        return false;
                    }
                    if (act == ops::ConflictAction::Skip) {
                        ++skipped_cnt;
                        return true;
                    }
                    if (act == ops::ConflictAction::KeepBoth) {
                        const std::wstring alt = suggest_alt();
                        return download_node(rpath, l_parent, alt, src_is_dir, fsz, mod_ft, fpol);
                    }
                    if (ck == ops::ConflictKind::TypeMismatchFileOverDir ||
                        ck == ops::ConflictKind::TypeMismatchDirOverFile) {
                        if (!remove_local_target(lpath)) {
                            last_err = L"无法替换本地同名冲突项：" + leaf;
                            return false;
                        }
                    } else if (ck == ops::ConflictKind::FolderMerge) {
                        if (act == ops::ConflictAction::MergeAndOverwriteFiles) next_pol = SubPolicy::OverwriteAll;
                        else if (act == ops::ConflictAction::MergeAndSkipFiles) next_pol = SubPolicy::SkipAll;
                    } else {
                        allow_ow = true;
                        if ((dst_fad.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
                            SetFileAttributesW(lpath.c_str(), dst_fad.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
                        }
                    }
                }

                if (src_is_dir) {
                    if (!CreateDirectoryW(lpath.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
                        last_err = L"无法创建本地目录：" + leaf;
                        return false;
                    }
                    const auto listed = remote::RemoteList(prof, rpath, true);
                    if (!listed.ok) {
                        last_err = listed.message.empty() ? L"读取远端目录失败" : listed.message;
                        return false;
                    }
                    const std::wstring rbase = remote::NormalizeRemotePath(rpath);
                    bool any_child_skipped = false;
                    for (const auto& child : listed.entries) {
                        const std::wstring child_r = (rbase == L"/") ? (L"/" + child.name) : (rbase + L"/" + child.name);
                        if (!child.is_directory && child.size_bytes > 0) {
                            transfer_total_bytes_.fetch_add(child.size_bytes, std::memory_order_relaxed);
                        }
                        const size_t sk_before = skipped_cnt;
                        if (!download_node(child_r, lpath, child.name, child.is_directory,
                                           child.size_bytes, child.modified_ft, next_pol)) {
                            return false;
                        }
                        if (skipped_cnt > sk_before) any_child_skipped = true;
                    }
                    if (delete_source_after && !any_child_skipped) {
                        const auto dr = remote::RemoteDelete(prof, rpath, true);
                        if (!dr.ok) {
                            last_err = L"已下载到本地，但删除远端源目录失败：" + dr.message;
                            return false;
                        }
                    }
                    ++ok_items;
                    return true;
                }

                auto prog = [this, done_prev](uint64_t done, uint64_t) -> bool {
                    transfer_done_bytes_.store(done_prev + done, std::memory_order_relaxed);
                    return !transfer_cancel_.load(std::memory_order_relaxed);
                };
                const auto r = remote::RemoteDownload(prof, rpath, lpath, prog, allow_ow);
                if (!r.ok) {
                    last_err = r.message.empty() ? L"远端下载失败" : r.message;
                    return false;
                }
                if (!delete_source_after) {
                    remote::RegisterSavedRemoteFile(prof, rpath, fsz, mod_ft, lpath);
                } else {
                    const auto dr = remote::RemoteDelete(prof, rpath, false);
                    if (!dr.ok) {
                        last_err = L"已下载到本地，但删除远端源文件失败：" + dr.message;
                        return false;
                    }
                }
                ++ok_items;
                done_prev += fsz;
                transfer_done_bytes_.store(done_prev, std::memory_order_relaxed);
                return true;
            };

        bool all_ok = true;
        for (const auto& it : items) {
            if (!download_node(it.remote_path, local_dest_dir, it.name,
                               it.is_directory, it.size_bytes, it.modified_ft, SubPolicy::Prompt)) {
                all_ok = false;
                break;
            }
        }

        if (delete_source_after) {
            remote::RemoveCachedProfileDirs(prof);
        }

        std::wstring toast;
        if (all_ok) {
            if (ok_items == 0 && skipped_cnt > 0) {
                toast = L"已跳过全部冲突项（共 " + std::to_wstring(skipped_cnt) + L" 项）";
            } else {
                toast = (delete_source_after ? L"已从远端移动到本地 (" : L"已从远端复制到本地 (") +
                        std::to_wstring(ok_items) + L" 项" +
                        (skipped_cnt > 0 ? (L"，已跳过 " + std::to_wstring(skipped_cnt) + L" 项)") : L")");
            }
        } else if (cancelled) {
            toast = L"传输已取消";
        } else {
            toast = last_err.empty() ? L"远端到本地传输失败" : last_err;
        }
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::StartRemoteToRemoteTransfer(const remote::RemoteProfile& src_prof, std::vector<RemoteTransferItem> items,
                                              const remote::RemoteProfile& dst_prof, std::wstring dst_remote_dir, bool is_move) {
    if (items.empty()) return;
    if (transfer_active_) { status_toast_ = L"当前已有传输任务正在进行，请稍候…"; Render(); return; }

    const std::wstring dst_base = remote::NormalizeRemotePath(dst_remote_dir);
    const bool same_server = (src_prof.protocol == dst_prof.protocol &&
                              src_prof.endpoint == dst_prof.endpoint &&
                              src_prof.port == dst_prof.port &&
                              src_prof.username == dst_prof.username);

    transfer_active_ = true;
    transfer_phase_ = 0.0f;
    transfer_cancel_.store(false, std::memory_order_relaxed);
    transfer_done_bytes_.store(0, std::memory_order_relaxed);
    transfer_total_bytes_.store(0, std::memory_order_relaxed);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    transfer_start_qpc_ = qpc.QuadPart;
    transfer_label_ = (is_move ? L"正在远端移动 " : L"正在远端复制 ") +
                      std::to_wstring(items.size()) + L" 项…";
    status_toast_ = transfer_label_;
    KickAnimation();
    Render();

    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, src_prof, dst_prof,
                                        items = std::move(items), dst_base, is_move, same_server]() {
        enum class SubPolicy : uint8_t { Prompt = 0, OverwriteAll, SkipAll };
        const bool dst_case_sens = (dst_prof.protocol == remote::RemoteProtocol::Sftp);
        auto norm_key = [&](const std::wstring& s) {
            return dst_case_sens ? s : core::ToLowerFast(s);
        };
        auto join_remote = [](const std::wstring& dir, const std::wstring& leaf) -> std::wstring {
            const std::wstring d = remote::NormalizeRemotePath(dir);
            return (d == L"/") ? (L"/" + leaf) : (d + L"/" + leaf);
        };
        auto make_unique_same_dir_copy = [&](const std::wstring& name,
                                             bool is_dir,
                                             const std::unordered_map<std::wstring, remote::RemoteEntry>& sibs) -> std::wstring {
            const size_t stem_len = core::ComputeRenameStemLength(name, is_dir);
            const std::wstring stem = name.substr(0, stem_len);
            const std::wstring ext = name.substr(stem_len);
            const std::wstring first = stem + L" - 副本" + ext;
            if (!sibs.contains(norm_key(first))) return first;
            for (int n = 2; n < 10000; ++n) {
                const std::wstring cand = stem + L" - 副本 (" + std::to_wstring(n) + L")" + ext;
                if (!sibs.contains(norm_key(cand))) return cand;
            }
            return first;
        };

        std::unordered_map<std::wstring, std::unordered_map<std::wstring, remote::RemoteEntry>> dst_dir_map;
        std::wstring last_err;
        auto get_dst_entries = [&](const std::wstring& rdir, bool& list_ok) -> std::unordered_map<std::wstring, remote::RemoteEntry>& {
            const std::wstring nd = remote::NormalizeRemotePath(rdir);
            auto it = dst_dir_map.find(nd);
            if (it != dst_dir_map.end()) { list_ok = true; return it->second; }
            auto& mp = dst_dir_map[nd];
            const auto listed = remote::RemoteList(dst_prof, nd, true);
            if (listed.ok) {
                list_ok = true;
                for (const auto& re : listed.entries) mp[norm_key(re.name)] = re;
            } else if (listed.not_found) {
                list_ok = true;
            } else {
                list_ok = false;
                last_err = listed.message.empty() ? L"读取目标远端目录失败" : listed.message;
            }
            return mp;
        };

        bool has_sticky_file = false, has_sticky_dir = false, has_sticky_mm = false;
        ops::ConflictAction sticky_file = ops::ConflictAction::Cancel;
        ops::ConflictAction sticky_dir = ops::ConflictAction::Cancel;
        ops::ConflictAction sticky_mm = ops::ConflictAction::Cancel;

        bool all_ok = true;
        bool cancelled = false;
        size_t done_cnt = 0;
        size_t skipped_cnt = 0;

        std::function<bool(const std::wstring&, const std::wstring&, const std::wstring&,
                           bool, uint64_t, uint64_t, SubPolicy, bool)> transfer_rnode =
            [&](const std::wstring& src_norm, const std::wstring& dst_parent, const std::wstring& desired_leaf,
                bool src_is_dir, uint64_t src_sz, uint64_t src_ft, SubPolicy fpol, bool is_top) -> bool {
                if (transfer_cancel_.load(std::memory_order_relaxed)) {
                    cancelled = true;
                    last_err = L"传输已取消";
                    return false;
                }
                if (same_server && src_is_dir && IsRemotePathInsideOrEqual(dst_parent, src_norm)) {
                    last_err = L"无法将远端文件夹复制或移动到它自身内部";
                    return false;
                }

                bool list_ok = true;
                auto& siblings = get_dst_entries(dst_parent, list_ok);
                if (!list_ok) return false;

                std::wstring leaf = desired_leaf;
                std::wstring dst_path = join_remote(dst_parent, leaf);
                if (is_top && same_server && src_norm == dst_path) {
                    if (is_move) {
                        ++skipped_cnt;
                        return true;
                    }
                    leaf = make_unique_same_dir_copy(desired_leaf, src_is_dir, siblings);
                    dst_path = join_remote(dst_parent, leaf);
                }

                const std::wstring key = norm_key(leaf);
                const auto ex_it = siblings.find(key);
                SubPolicy next_pol = fpol;
                bool allow_ow = false;
                bool merge_existing_dir = false;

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
                                ck, is_move, leaf,
                                remote::FormatRemoteLocationUri(src_prof, src_norm),
                                remote::FormatRemoteLocationUri(dst_prof, dst_path),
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
                                ck, is_move, leaf,
                                remote::FormatRemoteLocationUri(src_prof, src_norm),
                                remote::FormatRemoteLocationUri(dst_prof, dst_path),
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
                                ck, is_move, leaf,
                                remote::FormatRemoteLocationUri(src_prof, src_norm),
                                remote::FormatRemoteLocationUri(dst_prof, dst_path),
                                src_sz, ex.size_bytes, src_ft, ex.modified_ft, suggest_alt()
                            };
                            const auto cr = PromptTransferConflictFromWorker(info);
                            act = cr.action;
                            if (cr.apply_to_all && act != ops::ConflictAction::Cancel) {
                                has_sticky_mm = true; sticky_mm = act;
                            }
                        }
                    }

                    if (act == ops::ConflictAction::Cancel) {
                        cancelled = true;
                        last_err = L"传输已取消";
                        return false;
                    }
                    if (act == ops::ConflictAction::Skip) {
                        ++skipped_cnt;
                        return true;
                    }
                    if (act == ops::ConflictAction::KeepBoth) {
                        const std::wstring alt = suggest_alt();
                        return transfer_rnode(src_norm, dst_parent, alt, src_is_dir, src_sz, src_ft, fpol, false);
                    }
                    if (ck == ops::ConflictKind::TypeMismatchFileOverDir ||
                        ck == ops::ConflictKind::TypeMismatchDirOverFile) {
                        const auto dr = remote::RemoteDeleteRecursive(dst_prof, dst_path, ex.is_directory);
                        if (!dr.ok) {
                            last_err = dr.message.empty() ? L"无法替换目标远端同名冲突项" : dr.message;
                            return false;
                        }
                        siblings.erase(key);
                    } else if (ck == ops::ConflictKind::FolderMerge) {
                        merge_existing_dir = true;
                        if (act == ops::ConflictAction::MergeAndOverwriteFiles) next_pol = SubPolicy::OverwriteAll;
                        else if (act == ops::ConflictAction::MergeAndSkipFiles) next_pol = SubPolicy::SkipAll;
                    } else {
                        allow_ow = true;
                    }
                }

                auto prog = [this](uint64_t done, uint64_t total) -> bool {
                    transfer_done_bytes_.store(done, std::memory_order_relaxed);
                    if (total > 0) transfer_total_bytes_.store(total, std::memory_order_relaxed);
                    return !transfer_cancel_.load(std::memory_order_relaxed);
                };

                // Fast same-server direct Move/Copy ONLY when not merging into an already-existing folder!
                if (same_server && !merge_existing_dir) {
                    const auto r = is_move
                        ? remote::RemoteMove(src_prof, src_norm, dst_path, allow_ow)
                        : remote::RemoteCopy(src_prof, src_norm, dst_path, src_is_dir, allow_ow, prog);
                    if (!r.ok) {
                        last_err = r.message.empty() ? L"远端操作失败" : r.message;
                        return false;
                    }
                    if (allow_ow) remote::RemoveSavedRemoteFile(dst_prof, dst_path);
                    if (is_move) remote::RenameSavedRemoteFile(src_prof, src_norm, dst_path);
                    siblings[key] = {leaf, dst_path, src_is_dir, src_sz, L"", src_ft};
                    ++done_cnt;
                    return true;
                }

                if (src_is_dir) {
                    if (!merge_existing_dir) {
                        const auto mr = remote::RemoteMakeDir(dst_prof, dst_path);
                        if (!mr.ok) {
                            last_err = mr.message.empty() ? L"无法创建目标远端目录" : mr.message;
                            return false;
                        }
                        siblings[key] = {leaf, dst_path, true, 0, L"", src_ft};
                        dst_dir_map[remote::NormalizeRemotePath(dst_path)] = {};
                    }
                    const auto listed = remote::RemoteList(src_prof, src_norm, true);
                    if (!listed.ok) {
                        last_err = listed.message.empty() ? L"读取源远端目录失败" : listed.message;
                        return false;
                    }
                    bool any_child_skipped = false;
                    for (const auto& c : listed.entries) {
                        const size_t sk_before = skipped_cnt;
                        if (!transfer_rnode(join_remote(src_norm, c.name), dst_path, c.name,
                                            c.is_directory, c.size_bytes, c.modified_ft, next_pol, false)) {
                            return false;
                        }
                        if (skipped_cnt > sk_before) any_child_skipped = true;
                    }
                    if (is_move && !any_child_skipped) {
                        const auto dr = remote::RemoteDelete(src_prof, src_norm, true);
                        if (!dr.ok) {
                            last_err = L"已合并到目标远端，但删除源远端空目录失败：" + dr.message;
                            return false;
                        }
                    }
                    ++done_cnt;
                    return true;
                }

                // Cross-server file streaming bridge
                const auto br = remote::RemoteBridgeStreamCopy(src_prof, src_norm, dst_prof, dst_path, allow_ow, prog);
                if (!br.ok) {
                    last_err = br.message.empty() ? L"跨远端流式传输失败" : br.message;
                    return false;
                }
                if (allow_ow) remote::RemoveSavedRemoteFile(dst_prof, dst_path);
                if (is_move) {
                    const auto dr = remote::RemoteDelete(src_prof, src_norm, false);
                    if (!dr.ok) {
                        last_err = L"已复制到目标远端，但删除源远端文件失败：" + dr.message;
                        return false;
                    }
                    remote::RemoveSavedRemoteFile(src_prof, src_norm);
                }
                siblings[key] = {leaf, dst_path, false, src_sz, L"", src_ft};
                ++done_cnt;
                return true;
            };

        for (const auto& it : items) {
            const std::wstring src_norm = remote::NormalizeRemotePath(it.remote_path);
            if (!transfer_rnode(src_norm, dst_base, it.name, it.is_directory,
                                it.size_bytes, it.modified_ft, SubPolicy::Prompt, true)) {
                all_ok = false;
                break;
            }
        }

        remote::RemoveCachedProfileDirs(dst_prof);
        if (is_move) remote::RemoveCachedProfileDirs(src_prof);

        std::wstring toast;
        if (all_ok) {
            if (done_cnt == 0 && skipped_cnt > 0) {
                toast = L"已跳过全部冲突项（共 " + std::to_wstring(skipped_cnt) + L" 项）";
            } else {
                toast = (is_move ? L"远端移动完成 (" : L"远端复制完成 (") +
                        std::to_wstring(done_cnt) + L" 项" +
                        (skipped_cnt > 0 ? (L"，已跳过 " + std::to_wstring(skipped_cnt) + L" 项)") : L")");
            }
        } else if (cancelled) {
            toast = L"远端传输已取消";
        } else {
            toast = last_err.empty() ? L"远端传输失败" : last_err;
        }
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 0, 0);
    });
}

void BlinkWindow::CommitRemoteNewFolder(const std::wstring& raw_folder_name) {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    std::wstring folder_name = raw_folder_name;
    while (!folder_name.empty() && (folder_name.front() == L' ' || folder_name.front() == L'\t')) folder_name.erase(folder_name.begin());
    while (!folder_name.empty() && (folder_name.back() == L' ' || folder_name.back() == L'\t')) folder_name.pop_back();
    if (folder_name.empty() || !IsPaneRemote(pane)) {
        Render();
        return;
    }
    if (folder_name.find_first_of(L"\\/") != std::wstring::npos ||
        folder_name == L"." || folder_name == L"..") {
        status_toast_ = L"文件夹名称无效（不能为 . / .. 或包含斜杠）";
        Render();
        return;
    }
    const int ridx = pane.remote_idx;
    const auto prof = remotes_[static_cast<size_t>(ridx)];
    const bool case_sens = (prof.protocol == remote::RemoteProtocol::Sftp);
    const std::wstring nk = case_sens ? folder_name : core::ToLowerFast(folder_name);
    for (const auto& pe : pane.entries) {
        if ((case_sens ? pe.name : pe.name_lower) == nk) {
            status_toast_ = L"当前远端目录已存在同名项目：" + folder_name;
            Render();
            return;
        }
    }
    const std::wstring base = remote::NormalizeRemotePath(pane.remote_dir);
    const std::wstring target_dir = (base == L"/") ? (L"/" + folder_name) : (base + L"/" + folder_name);
    status_toast_ = L"正在新建远端文件夹：" + folder_name + L"…";
    Render();
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, ridx, prof, base, target_dir, folder_name]() {
        const auto r = remote::RemoteMakeDir(prof, target_dir);
        if (r.ok) {
            RemotePaneMutation mut;
            mut.kind = RemoteMutationKind::AddFolder;
            mut.remote_idx = ridx;
            mut.remote_dir = base;
            mut.new_path = target_dir;
            mut.new_name = folder_name;
            mut.highlight_new_item = true;
            mut.toast = L"已新建远端文件夹：" + folder_name;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                remote_mutation_queue_.push(std::move(mut));
            }
            PostMessageW(target, kMsgRemoteMutated, 0, 0);
            return;
        }
        if (r.auth_failed) RequestRemoteAuthPrompt(ridx, active_tab_, -1, base, r.message);
        std::wstring toast = r.message.empty() ? L"新建远端文件夹失败" : r.message;
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 2, 0);
    });
}

void BlinkWindow::CommitRemoteNewTextFile(const std::wstring& raw_name) {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    std::wstring file_name = raw_name;
    while (!file_name.empty() && (file_name.front() == L' ' || file_name.front() == L'\t')) file_name.erase(file_name.begin());
    while (!file_name.empty() && (file_name.back() == L' ' || file_name.back() == L'\t')) file_name.pop_back();
    if (file_name.empty() || !IsPaneRemote(pane)) {
        Render();
        return;
    }
    if (file_name.find_first_of(L"\\/") != std::wstring::npos ||
        file_name == L"." || file_name == L"..") {
        status_toast_ = L"文件名称无效（不能为 . / .. 或包含斜杠）";
        Render();
        return;
    }
    const int ridx = pane.remote_idx;
    const auto prof = remotes_[static_cast<size_t>(ridx)];
    const bool case_sens = (prof.protocol == remote::RemoteProtocol::Sftp);
    const std::wstring nk = case_sens ? file_name : core::ToLowerFast(file_name);
    for (const auto& pe : pane.entries) {
        if ((case_sens ? pe.name : pe.name_lower) == nk) {
            status_toast_ = L"当前远端目录已存在同名项目：" + file_name;
            Render();
            return;
        }
    }
    const std::wstring base = remote::NormalizeRemotePath(pane.remote_dir);
    const std::wstring target_file = (base == L"/") ? (L"/" + file_name) : (base + L"/" + file_name);
    status_toast_ = L"正在新建远端文件：" + file_name + L"…";
    Render();
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, ridx, prof, base, target_file, file_name]() {
        const auto r = remote::RemoteUploadBytes(prof, "", 0, target_file, false);
        if (r.ok) {
            RemotePaneMutation mut;
            mut.kind = RemoteMutationKind::AddFile;
            mut.remote_idx = ridx;
            mut.remote_dir = base;
            mut.new_path = target_file;
            mut.new_name = file_name;
            mut.highlight_new_item = true;
            mut.toast = L"已新建远端文件：" + file_name;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                remote_mutation_queue_.push(std::move(mut));
            }
            PostMessageW(target, kMsgRemoteMutated, 0, 0);
            return;
        }
        if (r.auth_failed) RequestRemoteAuthPrompt(ridx, active_tab_, -1, base, r.message);
        std::wstring toast = r.message.empty() ? L"新建远端文件失败" : r.message;
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, 2, 0);
    });
}

void BlinkWindow::DeleteSelectedRemoteItem() {
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (!IsPaneRemote(pane)) return;
    auto items = SelectedRemoteItemsOfPane(pane);
    if (items.empty()) return;

    const std::wstring prompt = (items.size() == 1)
        ? (L"确定要从远端服务器永久删除「" + items[0].name + L"」吗？\n\n远端删除不可恢复。")
        : (L"确定要从远端服务器永久删除这 " + std::to_wstring(items.size()) + L" 个项目吗？\n\n远端删除不可恢复。");
    if (MessageBoxW(hwnd_, prompt.c_str(), L"Blink - 确认删除远端项",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    const int ridx = pane.remote_idx;
    const std::wstring cur_rdir = remote::NormalizeRemotePath(pane.remote_dir);
    const auto prof = remotes_[static_cast<size_t>(ridx)];
    HWND target = hwnd_;
    pool_.Post(core::TaskLane::HeavyIo, [this, target, ridx, cur_rdir, prof, items = std::move(items)]() {
        std::vector<std::wstring> removed;
        std::wstring last_err;
        for (const auto& it : items) {
            const auto r = remote::RemoteDeleteRecursive(prof, it.remote_path, it.is_directory);
            if (r.ok) {
                removed.push_back(it.remote_path);
                remote::RemoveSavedRemoteFile(prof, it.remote_path);
                if (it.is_directory) remote::RemoveCachedRemoteDir(prof, it.remote_path);
            } else {
                if (r.auth_failed) RequestRemoteAuthPrompt(ridx, active_tab_, -1, cur_rdir, r.message);
                last_err = r.message;
                break;
            }
        }
        if (!removed.empty() && removed.size() == items.size()) {
            RemotePaneMutation mut;
            mut.kind = RemoteMutationKind::RemovePaths;
            mut.remote_idx = ridx;
            mut.remote_dir = cur_rdir;
            mut.removed_paths = std::move(removed);
            mut.toast = L"已删除远端项 (" + std::to_wstring(items.size()) + L" 项)";
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                remote_mutation_queue_.push(std::move(mut));
            }
            PostMessageW(target, kMsgRemoteMutated, 0, 0);
            return;
        }
        remote::RemoveCachedRemoteDir(prof, cur_rdir);
        std::wstring toast = last_err.empty() ? L"删除远端项失败" : last_err;
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            transfer_result_toast_ = std::move(toast);
        }
        PostMessageW(target, kMsgTransferDone, removed.empty() ? 2 : 0, 0);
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
            ApplyCustomHomeOrdersLocked();
        }
        PostMessageW(target, kMsgDrivesReady, 0, 0);
    });
}

void BlinkWindow::PickWallpaperFile() {
    wchar_t file_buf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"图片与动态背景 (*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.gif;*.mp4;*.mov;*.mkv;*.wmv;*.avi;*.webm;*.m4v)\0*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.gif;*.mp4;*.mov;*.mkv;*.wmv;*.avi;*.webm;*.m4v\0图片与动图 (*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.gif)\0*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.gif\0视频文件 (*.mp4;*.mov;*.mkv;*.wmv;*.avi;*.webm;*.m4v)\0*.mp4;*.mov;*.mkv;*.wmv;*.avi;*.webm;*.m4v\0所有文件 (*.*)\0*.*\0";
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
    animated_wallpaper_.Stop();
    host_.ClearVideoLayer();
    wallpaper_bmp_.Reset();
    const std::wstring& path = settings_.theme.background_image_path;
    if (path.empty() || !host_.Context()) {
        show_video_settings_ = false;
        return;
    }
    const auto kind = ui::DetectWallpaperMediaKind(path);
    if (kind != ui::WallpaperMediaKind::Video) {
        show_video_settings_ = false;
    }
    if (kind == ui::WallpaperMediaKind::Gif || kind == ui::WallpaperMediaKind::Video) {
        ui::WallpaperPlaybackConfig cfg;
        cfg.audio_enabled = (!opts_.is_inprocess_child) && settings_.wallpaper_video_audio;
        cfg.pause_mode = settings_.wallpaper_pause_mode;
        cfg.target_fps = settings_.wallpaper_fps;
        animated_wallpaper_.NotifyWindowSize(host_.WidthPx(), host_.HeightPx());
        if (animated_wallpaper_.Start(path, hwnd_, kMsgWallpaperFrame, cfg, host_.D3DDevice())) {
            return;
        }
    }
    wallpaper_bmp_ = ui::LoadBitmapFromFile(host_.Context(), path);
}

void BlinkWindow::ReloadLocateBadgeBitmap() {
    locate_badge_bmp_.Reset();
    const std::wstring& path = settings_.theme.locate_badge_image;
    if (path.empty() || !host_.Context()) return;
    locate_badge_bmp_ = ui::LoadBitmapFromFile(host_.Context(), path);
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
    startup_ms_ = core::ComputeElapsedMillisFromQpc(opts_.start_qpc, now.QuadPart, opts_.qpc_freq);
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


void BlinkWindow::ToggleSidebarTreeTarget(const SidebarToggleTarget& tgt, bool force_reload) {
    if (tgt.node_key.empty() || tgt.path.empty()) return;
    uint64_t gen = 0;
    const auto act = sidebar_tree_.ToggleNode(tgt.node_key, tgt.path, tgt.remote_idx, gen, force_reload);
    if (act == core::SidebarToggleAction::NeedsAsyncLoad) {
        DispatchSidebarTreeLoad(tgt.node_key, tgt.path, tgt.remote_idx, gen);
    }
    Render();
}

void BlinkWindow::DispatchSidebarTreeLoad(const std::wstring& node_key,
                                          const std::wstring& path,
                                          int remote_idx,
                                          uint64_t gen) {
    if (!hwnd_ || shutting_down_.load(std::memory_order_relaxed)) return;
    const bool show_hidden = settings_.show_hidden;
    HWND target = hwnd_;

    if (remote_idx < 0) {
        pool_.Post(core::TaskLane::Realtime, [this, target, node_key, path, gen, show_hidden]() {
            auto subdirs = core::EnumerateSubdirectories(path, show_hidden);
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                sidebar_tree_queue_.push({node_key, gen, std::move(subdirs)});
            }
            if (target && IsWindow(target)) {
                PostMessageW(target, kMsgSidebarTreeReady, 0, 0);
            }
        });
        return;
    }

    if (remote_idx >= static_cast<int>(remotes_.size())) return;
    const auto prof = remotes_[static_cast<size_t>(remote_idx)];
    const std::wstring norm_rdir = remote::NormalizeRemotePath(path.empty() ? L"/" : path);
    pool_.Post(core::TaskLane::BackgroundUi,
               [this, target, node_key, remote_idx, prof, norm_rdir, gen, show_hidden]() {
                   auto res = remote::RemoteList(prof, norm_rdir);
                   std::vector<remote::RemoteEntry> src_entries;
                   if (res.ok) {
                       src_entries = std::move(res.entries);
                       remote::SaveCachedRemoteDir(prof, norm_rdir, src_entries);
                   } else {
                       if (res.auth_failed) {
                           RequestRemoteAuthPrompt(remote_idx, active_tab_, -1, norm_rdir, res.message);
                       }
                       remote::LoadCachedRemoteDir(prof, norm_rdir, src_entries);
                   }
                   std::vector<core::SubdirEntry> subdirs;
                   for (const auto& e : src_entries) {
                       if (!e.is_directory || e.name.empty() || e.name == L"." || e.name == L"..") continue;
                       const bool dot_hidden = (e.name[0] == L'.');
                       if (!show_hidden && dot_hidden) continue;
                       core::SubdirEntry sd;
                       sd.name = e.name;
                       sd.name_lower = core::ToLowerFast(e.name);
                       sd.full_path = remote::NormalizeRemotePath(
                           (norm_rdir == L"/") ? (L"/" + e.name) : (norm_rdir + L"/" + e.name));
                       sd.is_hidden = dot_hidden;
                       subdirs.push_back(std::move(sd));
                       if (subdirs.size() >= 1000) break;
                   }
                   std::sort(subdirs.begin(), subdirs.end(),
                             [](const core::SubdirEntry& a, const core::SubdirEntry& b) {
                                 return core::CompareNaturalNames(a.name, b.name) < 0;
                             });
                   {
                       std::lock_guard<std::mutex> lock(data_mutex_);
                       sidebar_tree_queue_.push({node_key, gen, std::move(subdirs)});
                   }
                   if (target && IsWindow(target)) {
                       PostMessageW(target, kMsgSidebarTreeReady, 0, 0);
                   }
               });
}

void BlinkWindow::DrainSidebarTreeResults() {
    std::queue<SidebarTreeLoadResult> q;
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        std::swap(q, sidebar_tree_queue_);
    }
    bool changed = false;
    while (!q.empty()) {
        auto r = std::move(q.front());
        q.pop();
        if (sidebar_tree_.ApplyLoadedChildren(r.node_key, r.generation, std::move(r.children))) {
            changed = true;
        }
    }
    if (changed) {
        Render();
    }
}

void BlinkWindow::RefreshExpandedSidebarNodesForLocalDir(const std::wstring& local_dir) {
    if (local_dir.empty() || core::IsRecycleBinPath(local_dir)) return;
    sidebar_tree_.InvalidateCachedPath(local_dir, -1);
    const auto keys = sidebar_tree_.FindExpandedKeysForLocalPath(local_dir);
    for (const auto& k : keys) {
        uint64_t gen = 0;
        std::wstring cpath;
        int ridx = -1;
        if (sidebar_tree_.BeginRefreshIfExpanded(k, gen, &cpath, &ridx)) {
            DispatchSidebarTreeLoad(k, cpath.empty() ? local_dir : cpath, -1, gen);
        }
    }
}

void BlinkWindow::RefreshExpandedSidebarNodesForRemoteDir(int remote_idx, const std::wstring& remote_dir) {
    if (remote_idx < 0 || remote_idx >= static_cast<int>(remotes_.size())) return;
    sidebar_tree_.InvalidateCachedPath(remote_dir, remote_idx);
    const auto keys = sidebar_tree_.FindExpandedKeysForRemotePath(remote_idx, remote_dir);
    for (const auto& k : keys) {
        uint64_t gen = 0;
        std::wstring cpath;
        int ridx = remote_idx;
        if (sidebar_tree_.BeginRefreshIfExpanded(k, gen, &cpath, &ridx)) {
            DispatchSidebarTreeLoad(k, cpath.empty() ? remote_dir : cpath, remote_idx, gen);
        }
    }
}

void BlinkWindow::RefreshAllExpandedSidebarNodes() {
    const auto expanded = sidebar_tree_.GetExpandedNodes();
    for (const auto& info : expanded) {
        uint64_t gen = 0;
        if (sidebar_tree_.BeginRefreshIfExpanded(info.node_key, gen)) {
            DispatchSidebarTreeLoad(info.node_key, info.canonical_path, info.remote_idx, gen);
        }
    }
}

void BlinkWindow::CancelAllFolderSizeJobs() {
    for (int p = 0; p < 2; ++p) {
        if (folder_size_cancel_[p]) {
            folder_size_cancel_[p]->store(true, std::memory_order_relaxed);
            folder_size_cancel_[p].reset();
        }
    }
}

void BlinkWindow::SchedulePaneFolderSizes(int tab_idx, int pane_idx) {
    if (!settings_.show_folder_sizes || shutting_down_.load(std::memory_order_relaxed)) return;
    if (tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    if (pane_idx < 0 || pane_idx > 1) return;

    auto& pane = tabs_[static_cast<size_t>(tab_idx)].panes[pane_idx];
    if (pane.IsRemote() || pane.IsRecycleBin() || pane.is_search_view || pane.current_path.empty()) return;

    if (folder_size_cancel_[pane_idx]) {
        folder_size_cancel_[pane_idx]->store(true, std::memory_order_relaxed);
        folder_size_cancel_[pane_idx].reset();
    }

    // Tier 1 (0ms synchronous): FolderSizeCache + BLK6 walked index pre-fill!
    bool blk_has_sizes = false;
    std::unordered_map<std::wstring, uint64_t> blk_map;
    if (!index_building_) {
        std::lock_guard<std::mutex> blk_lk(blk_index_mutex_);
        if (blk_index_.IsOpen()) {
            blk_map = blk_index_.LookupImmediateChildFolderSizes(pane.current_path, &blk_has_sizes);
        }
    }

    const bool is_slow_or_virtual = core::IsPotentiallySlowOrVirtualPath(pane.current_path) ||
                                    remote::IsPathOnMountedRemoteDrive(pane.current_path);

    struct PendingDirJob {
        std::wstring name_lower;
        std::wstring full_path;
        uint64_t modified_ft = 0;
    };
    std::vector<PendingDirJob> bg_jobs;
    bool any_sync_applied = false;

    for (auto& e : pane.entries) {
        if (!e.is_directory) continue;
        const std::wstring child_full = core::JoinPath(pane.current_path, e.name);
        uint64_t cached_bytes = 0;
        bool is_fresh = false;
        if (folder_size_cache_.TryGet(child_full, e.modified_ft, cached_bytes, &is_fresh)) {
            e.size_bytes = cached_bytes;
            pane.known_sized_folders_lower.insert(e.name_lower);
            any_sync_applied = true;
            if (!is_fresh && !is_slow_or_virtual && !e.is_reparse && !e.is_cloud_offline && bg_jobs.size() < 256) {
                bg_jobs.push_back({e.name_lower, child_full, e.modified_ft});
            }
            continue;
        }
        if (blk_has_sizes) {
            auto bit = blk_map.find(e.name_lower);
            if (bit != blk_map.end()) {
                e.size_bytes = bit->second;
                pane.known_sized_folders_lower.insert(e.name_lower);
                any_sync_applied = true;
                folder_size_cache_.Put(child_full, e.modified_ft, bit->second);
                continue; // Already resolved from BLK6 index -> zero background disk walk needed!
            }
        }
        if (!is_slow_or_virtual && !e.is_reparse && !e.is_cloud_offline && bg_jobs.size() < 64) {
            bg_jobs.push_back({e.name_lower, child_full, e.modified_ft});
        }
    }

    if (any_sync_applied) {
        if (pane.sort_field == core::SortField::Size || pane.group_by == core::GroupByMode::FileSize) {
            pane.ResortPreservingSelection();
        } else {
            pane.RecomputeMaxEntrySize();
            if (!pane.groups.empty()) {
                pane.ResortPreservingSelection();
            }
        }
    }

    // Skip background recursive walks on drive roots like "C:\" where huge system dirs live unless <= 64 dirs,
    // while capping visited entries per subfolder so background I/O always completes smoothly.
    if (bg_jobs.empty() || !hwnd_) return;
    const bool is_drive_root = (pane.current_path.size() <= 3 && pane.current_path.size() >= 2 && pane.current_path[1] == L':');
    const uint32_t per_dir_entry_cap = is_drive_root ? 50000u : 100000u;

    auto cancel_tok = std::make_shared<std::atomic<bool>>(false);
    folder_size_cancel_[pane_idx] = cancel_tok;
    const uint64_t gen = pane.load_generation;
    const std::wstring parent_dir = pane.current_path;
    HWND target = hwnd_;

    pool_.Post(core::TaskLane::HeavyIo,
               [this, target, tab_idx, pane_idx, gen, parent_dir, per_dir_entry_cap,
                cancel_tok, jobs = std::move(bg_jobs)]() {
                   // Engage Windows EcoQoS (ThreadPowerThrottling) + THREAD_PRIORITY_LOWEST while walking
                   // background folder sizes so laptop CPUs stay on efficiency cores without boosting fans!
                   struct ScopedEcoThread {
                       struct PowerThrottlingState {
                           ULONG Version;
                           ULONG ControlMask;
                           ULONG StateMask;
                       };
                       using SetThreadInfoFn = BOOL(WINAPI*)(HANDLE, int, PVOID, DWORD);
                       HANDLE th = GetCurrentThread();
                       int prev_prio = GetThreadPriority(th);
                       SetThreadInfoFn set_info = nullptr;
                       ScopedEcoThread() noexcept {
                           SetThreadPriority(th, THREAD_PRIORITY_LOWEST);
                           if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
                               set_info = reinterpret_cast<SetThreadInfoFn>(GetProcAddress(k32, "SetThreadInformation"));
                           }
                           if (set_info) {
                               PowerThrottlingState eco{1u, 1u /* EXECUTION_SPEED */, 1u /* Enable EcoQoS */};
                               set_info(th, 4 /* ThreadPowerThrottling */, &eco, sizeof(eco));
                           }
                       }
                       ~ScopedEcoThread() noexcept {
                           if (set_info) {
                               PowerThrottlingState normal{1u, 1u, 0u /* Disable EcoQoS */};
                               set_info(th, 4, &normal, sizeof(normal));
                           }
                           if (prev_prio != THREAD_PRIORITY_ERROR_RETURN) {
                               SetThreadPriority(th, prev_prio);
                           }
                       }
                   } eco_guard;

                   std::vector<std::pair<std::wstring, uint64_t>> batch;
                   batch.reserve(jobs.size());
                   uint64_t last_flush_ms = GetTickCount64();

                   for (const auto& j : jobs) {
                       if (cancel_tok->load(std::memory_order_relaxed) ||
                           shutting_down_.load(std::memory_order_relaxed)) {
                           return;
                       }
                       // Skip Windows\WinSxS on drive roots and massive AppData cache trees on user profile root
                       if ((_wcsicmp(j.name_lower.c_str(), L"windows") == 0 && parent_dir.size() <= 3) ||
                           _wcsicmp(j.name_lower.c_str(), L"appdata") == 0) {
                           continue;
                       }
                       bool completed = false;
                       const uint64_t sz = core::ComputeDirectoryTreeBytes(
                           j.full_path, cancel_tok.get(), per_dir_entry_cap, &completed);
                       if (cancel_tok->load(std::memory_order_relaxed) ||
                           shutting_down_.load(std::memory_order_relaxed)) {
                           return;
                       }
                       if (completed) {
                           folder_size_cache_.Put(j.full_path, j.modified_ft, sz);
                           batch.emplace_back(j.name_lower, sz);
                       }

                       const uint64_t now_ms = GetTickCount64();
                       if (!batch.empty() && (now_ms - last_flush_ms) >= 240) {
                           last_flush_ms = now_ms;
                           {
                               std::lock_guard<std::mutex> lk(data_mutex_);
                               folder_size_queue_.push({tab_idx, pane_idx, gen, parent_dir, std::move(batch)});
                           }
                           batch.clear();
                           if (target && IsWindow(target)) {
                               PostMessageW(target, kMsgFolderSizesReady, 0, 0);
                           }
                       }
                   }

                   if (!batch.empty() && !cancel_tok->load(std::memory_order_relaxed) &&
                       !shutting_down_.load(std::memory_order_relaxed)) {
                       {
                           std::lock_guard<std::mutex> lk(data_mutex_);
                           folder_size_queue_.push({tab_idx, pane_idx, gen, parent_dir, std::move(batch)});
                       }
                       if (target && IsWindow(target)) {
                           PostMessageW(target, kMsgFolderSizesReady, 0, 0);
                       }
                   }
               });
}

void BlinkWindow::DrainFolderSizeResults() {
    std::queue<FolderSizeBatchResult> q;
    {
        std::lock_guard<std::mutex> lk(data_mutex_);
        std::swap(q, folder_size_queue_);
    }
    if (!settings_.show_folder_sizes) return;

    bool any_updated = false;
    while (!q.empty()) {
        auto res = std::move(q.front());
        q.pop();
        if (res.tab_idx < 0 || res.tab_idx >= static_cast<int>(tabs_.size())) continue;
        if (res.pane_idx < 0 || res.pane_idx > 1) continue;
        auto& pane = tabs_[static_cast<size_t>(res.tab_idx)].panes[res.pane_idx];
        if (pane.load_generation != res.generation || pane.IsRemote() || pane.is_search_view) continue;
        if (core::ToLowerFast(pane.current_path) != core::ToLowerFast(res.parent_dir)) continue;

        std::unordered_map<std::wstring, uint64_t> sz_map;
        sz_map.reserve(res.sizes.size());
        for (auto& kv : res.sizes) {
            sz_map[kv.first] = kv.second;
        }

        bool pane_changed = false;
        for (auto& e : pane.entries) {
            if (!e.is_directory) continue;
            auto it = sz_map.find(e.name_lower);
            if (it != sz_map.end()) {
                if (e.size_bytes != it->second || !pane.HasKnownFolderSize(e.name_lower)) {
                    e.size_bytes = it->second;
                    pane.known_sized_folders_lower.insert(e.name_lower);
                    pane_changed = true;
                }
            }
        }

        if (pane_changed) {
            const float saved_scroll = pane.scroll_y.target;
            if (pane.sort_field == core::SortField::Size || pane.group_by == core::GroupByMode::FileSize) {
                pane.ResortPreservingSelection();
                pane.scroll_y.Snap(std::clamp(saved_scroll, 0.0f, std::max(0.0f, pane.max_scroll)));
            } else {
                pane.RecomputeMaxEntrySize();
                if (!pane.groups.empty()) {
                    for (auto& g : pane.groups) {
                        uint64_t gsum = 0;
                        const int end_vi = std::min(static_cast<int>(pane.visible_indices.size()), g.first_vis_idx + g.vis_count);
                        for (int vi = g.first_vis_idx; vi < end_vi; ++vi) {
                            gsum += pane.entries[pane.visible_indices[static_cast<size_t>(vi)]].size_bytes;
                        }
                        if (!g.collapsed) g.total_bytes = gsum;
                    }
                }
            }
            if (res.tab_idx == active_tab_) {
                any_updated = true;
            }
        }
    }

    if (any_updated) {
        if (show_preview_pane_) RefreshPreviewForSelection();
        Render();
    }
}

} // namespace blink::app
