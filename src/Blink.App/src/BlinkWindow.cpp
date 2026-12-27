#include "BlinkWindow.h"
#include "Blink/Agent/AgentBridge.h"
#include <fstream>
#include <sstream>
#include "Blink/Core/Logger.h"
#include <commdlg.h>
#include <dbt.h>
#include "ConflictDialog.h"
#include "DragDrop.h"
#include "FolderPickerDialog.h"
#include "PropertiesDialog.h"
#include "RemoteDialog.h"
#include "RemoteManagerDialog.h"
#include "SettingsDialog.h"
#include "ShareManagerDialog.h"
#include "Updater.h"
#include "Blink/UI/IconPainter.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <dwmapi.h>
#include <memory>
#include <shellapi.h>
#include <windowsx.h>

namespace blink::app {

namespace {

constexpr core::ColorRgba kAccentSwatches[] = {
    {0.29f, 0.62f, 1.00f, 1.0f}, // Fluent Sky
    {0.56f, 0.44f, 0.98f, 1.0f}, // Iris Violet
    {0.16f, 0.76f, 0.62f, 1.0f}, // Mint Teal
    {0.96f, 0.56f, 0.24f, 1.0f}, // Warm Amber
    {0.93f, 0.36f, 0.54f, 1.0f}, // Rose Coral
};

const wchar_t* kFolderColorKeys[] = {
    L"gold", L"blue", L"violet", L"mint", L"rose", L"slate"
};

BlinkWindow* g_primary_window = nullptr;
BlinkWindow* g_spare_window = nullptr;
std::mutex g_live_windows_mu;
std::vector<BlinkWindow*> g_live_windows;

struct SshHostKeyUiReq {
    std::wstring msg;
    UINT flags = 0;
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool approved = false;
};

struct TransferConflictUiReq {
    ops::TransferConflictInfo info;
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    ops::ConflictResolution result{};
};

void ForceWindowToForeground(HWND hw) {
    if (!hw) return;
    if (!IsWindowVisible(hw)) ShowWindow(hw, SW_SHOW);
    if (IsIconic(hw)) ShowWindow(hw, SW_RESTORE);
    SetForegroundWindow(hw);
    BringWindowToTop(hw);
    if (GetForegroundWindow() != hw) {
        // Zero-blocking foreground activation (never AttachThreadInput to a busy 3rd-party UI thread)
        SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(hw, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hw);
        BringWindowToTop(hw);
        SetFocus(hw);
    }
}

} // namespace

BlinkWindow::BlinkWindow(StartupOptions opts)
    : opts_(std::move(opts)) {
    core::EnsureValidQpcTiming(opts_.start_qpc, opts_.qpc_freq);
    last_tick_qpc_ = opts_.start_qpc;
    is_spare_ = opts_.start_as_spare;
    if (opts_.is_primary_instance) g_primary_window = this;
    {
        std::lock_guard<std::mutex> lk(g_live_windows_mu);
        g_live_windows.push_back(this);
    }
    if (opts_.has_shared_state) {
        settings_ = opts_.shared_settings;
        remotes_ = opts_.shared_remotes;
        share_cfg_ = opts_.shared_share_cfg;
        is_default_fm_ = opts_.shared_is_default_fm;
        drives_ = opts_.shared_drives;
        places_ = opts_.shared_places;
    } else {
        settings_ = core::LoadSettings();
        remotes_ = remote::LoadRemoteProfiles();
        ApplyCustomRemoteOrder();
        share_cfg_ = remote::LoadShareConfig();
        is_default_fm_ = IsBlinkDefaultFileManager();
        if (opts_.is_primary_instance && !opts_.measure_startup && opts_.bench_dir.empty()) {
            if (!settings_.prefer_default_fm_set) {
                settings_.prefer_default_fm = is_default_fm_ || HasVolatileDefaultFmRunEntry();
                settings_.prefer_default_fm_set = true;
                core::SaveSettings(settings_);
            }
            SyncAndHealBlinkStartupRegistrations(settings_.prefer_default_fm);
            is_default_fm_ = IsBlinkDefaultFileManager();
        }
    }
    palette_ = core::ResolvePalette(settings_.theme);
    if (!opts_.has_shared_state) {
        ui::SetGlobalIconStyle({
            settings_.theme.global_folder_icon,
            settings_.theme.global_folder_front_icon,
            settings_.theme.global_file_icon,
            settings_.theme.folder_content_preview,
            settings_.theme.global_icon_override_custom,
        });
    }
    drawer_anim_.Snap(0.0f);
    preview_anim_.Snap(0.0f);
    ctx_anim_.Snap(1.0f);
    pane_enter_anim_[0].Snap(1.0f);
    pane_enter_anim_[1].Snap(1.0f);

    TabWorkspace initial;
    initial.split_mode = settings_.split_pane;
    initial.panes[0].view_mode = settings_.default_view;
    initial.panes[1].view_mode = settings_.default_view;
    initial.panes[0].group_by = settings_.group_by;
    initial.panes[1].group_by = settings_.group_by;
    tabs_.push_back(std::move(initial));
}

void BlinkWindow::BroadcastRemoteEditSyncEvent(const remote::RemoteEditSyncEvent& ev) {
    std::vector<HWND> targets;
    {
        std::lock_guard<std::mutex> lk(g_live_windows_mu);
        for (BlinkWindow* w : g_live_windows) {
            if (!w || w->is_spare_ || w->shutting_down_.load(std::memory_order_relaxed) || !w->hwnd_) continue;
            {
                std::lock_guard<std::mutex> dlk(w->data_mutex_);
                w->remote_edit_sync_queue_.push(ev);
            }
            targets.push_back(w->hwnd_);
        }
    }
    for (HWND hw : targets) {
        if (IsWindow(hw)) PostMessageW(hw, kMsgRemoteMutated, 0, 0);
    }
}

BlinkWindow::~BlinkWindow() {
    shutting_down_.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_live_windows_mu);
        g_live_windows.erase(std::remove(g_live_windows.begin(), g_live_windows.end(), this),
                             g_live_windows.end());
    }
    CancelAllFolderSizeJobs();
    if (!opts_.is_inprocess_child || g_primary_window == this) {
        remote::SetRemoteEditSyncCallback(nullptr);
        remote::SetSshHostKeyPromptCallback(nullptr);
        remote::FlushAllDirtyRemoteEditsSync();
    }
    if (global_hotkey_registered_ && hwnd_) {
        UnregisterHotKey(hwnd_, kGlobalSummonHotkeyId);
        global_hotkey_registered_ = false;
    }
    if (quick_search_hotkey_registered_ && hwnd_) {
        UnregisterHotKey(hwnd_, kQuickSearchHotkeyId);
        quick_search_hotkey_registered_ = false;
    }
    quick_search_bar_.Shutdown();
    if (!opts_.is_inprocess_child) {
        RemoveTrayIcon();
        remote::StopClipboardSync();
        remote::StopShareServer();
        if (hwnd_) RemoveClipboardFormatListener(hwnd_);
    }
    shell_select_bridge_.Shutdown();
    pane_watchers_[0].Stop();
    pane_watchers_[1].Stop();
    HideTabGhost();
    if (g_spare_window == this) g_spare_window = nullptr;
    if (g_primary_window == this) g_primary_window = nullptr;
    if (hwnd_) {
        ui::UnregisterIconNotifyWindow(hwnd_);
        ui::UnregisterThumbnailNotifyWindow(hwnd_);
    }
    RevokeOleDropTarget();
    if (!opts_.is_inprocess_child) {
        ui::ShutdownThumbnailCache();
        ui::ClearSystemIconCache();
    }
    if (hwnd_ && animating_) KillTimer(hwnd_, kAnimTimerId);
    if (edit_font_) DeleteObject(edit_font_);
}

bool BlinkWindow::Create(HINSTANCE instance, int cmd_show) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &BlinkWindow::StaticWndProc;
    wc.hInstance = instance;
    wc.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"BlinkV2MainWindowClass";
    RegisterClassExW(&wc);

    // Strip WS_SYSMENU so Win11 DWM never draws duplicate native _ / □ / × caption buttons
    // over our custom Direct2D caption icons while preserving rounded corners, shadow & snapping.
    int win_x = CW_USEDEFAULT;
    int win_y = CW_USEDEFAULT;
    if (opts_.has_initial_pos) {
        win_x = opts_.initial_x;
        win_y = opts_.initial_y;
        POINT pt{win_x + 160, win_y + 20};
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi)) {
            win_x = std::clamp(win_x, static_cast<int>(mi.rcWork.left) - 400, static_cast<int>(mi.rcWork.right) - 200);
            win_y = std::clamp(win_y, static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom) - 120);
        }
    } else if (opts_.is_inprocess_child) {
        if (HWND fg = GetForegroundWindow()) {
            RECT fr{};
            if (GetWindowRect(fg, &fr)) {
                win_x = fr.left + 28;
                win_y = fr.top + 28;
                MONITORINFO mi{sizeof(mi)};
                if (GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) {
                    if (win_x + 400 > mi.rcWork.right || win_y + 300 > mi.rcWork.bottom) {
                        win_x = mi.rcWork.left + 64;
                        win_y = mi.rcWork.top + 48;
                    }
                }
            }
        }
    }
    const DWORD win_style = (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU) | WS_CLIPCHILDREN;
    hwnd_ = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP,
        wc.lpszClassName,
        L"Blink",
        win_style,
        win_x, win_y,
        1320, 800,
        nullptr, nullptr, instance, this);
    if (!hwnd_) return false;

    // Hidden child Edit control for native IME address bar & instant filter input
    edit_hwnd_ = CreateWindowExW(
        0, L"EDIT", L"",
        WS_CHILD | ES_AUTOHSCROLL | ES_LEFT,
        0, 0, 100, 24,
        hwnd_, reinterpret_cast<HMENU>(101), instance, nullptr);
    if (edit_hwnd_) {
        SetWindowLongPtrW(edit_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        orig_edit_proc_ = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(edit_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&BlinkWindow::StaticEditProc)));
    }

    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    const float dpi = static_cast<float>(GetDpiForWindow(hwnd_));
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const uint32_t w = static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left));
    const uint32_t h = static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top));

    if (!host_.Initialize(hwnd_, w, h, dpi)) return false;
    ui::RegisterIconNotifyWindow(hwnd_, kMsgThumbReady);
    ui::InitThumbnailCache(hwnd_, kMsgThumbReady);
    if (settings_.full_debug_log || core::IsFullLogEnabled()) {
        core::SetFullLogEnabled(true);
        if (!opts_.is_inprocess_child) {
            core::StartUiWatchdog(hwnd_);
            core::LogLine(L"APP", L"BlinkWindow initialized (full_debug_log=1, watchdog=500ms)");
        }
    }
    if (!opts_.is_inprocess_child) {
        ui::RegisterRemoteIconFetcher([this](const std::wstring& key, bool large) -> HICON {
            if (key.rfind(L"remote://", 0) != 0) return nullptr;
            const size_t bar = key.find(L'|', 9);
            if (bar == std::wstring::npos) return nullptr;
            const int ridx = _wtoi(key.substr(9, bar - 9).c_str());
            const std::wstring rpath = key.substr(bar + 1);
            const ULONGLONG icon_t0 = GetTickCount64();
            remote::RemoteProfile prof;
            {
                std::lock_guard<std::mutex> lk(data_mutex_);
                if (ridx < 0 || ridx >= static_cast<int>(remotes_.size())) return nullptr;
                prof = remotes_[static_cast<size_t>(ridx)];
            }
            const std::wstring mpath = remote::ResolveRemoteToMountedLocalPath(prof.name, rpath);
            if (!mpath.empty()) {
                SHFILEINFOW sfi{};
                const UINT flags = SHGFI_ICON | (large ? SHGFI_LARGEICON : SHGFI_SMALLICON);
                if (SHGetFileInfoW(mpath.c_str(), 0, &sfi, sizeof(sfi), flags) && sfi.hIcon) {
                    if (core::IsFullLogEnabled()) {
                        core::LogLine(L"ICON", L"RemoteIcon mounted-hit path=" + rpath +
                            L" dt=" + std::to_wstring(GetTickCount64() - icon_t0) + L"ms");
                    }
                    return sfi.hIcon;
                }
            }
            HICON ico = static_cast<HICON>(remote::ExtractRemoteExeOrIcoIcon(prof, rpath, large));
            if (core::IsFullLogEnabled()) {
                core::LogLine(L"ICON", L"RemoteIcon extract path=" + rpath +
                    L" got=" + (ico ? L"1" : L"0") +
                    L" dt=" + std::to_wstring(GetTickCount64() - icon_t0) + L"ms");
            }
            return ico;
        });
        ui::RegisterSlowPathChecker([](const std::wstring& p) -> bool {
            return core::IsPotentiallySlowOrVirtualPath(p) || remote::IsPathOnMountedRemoteDrive(p);
        });
    }
    if (opts_.is_primary_instance && !opts_.measure_startup) {
        msg_taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        if (msg_taskbar_created_ != 0) {
            ChangeWindowMessageFilterEx(hwnd_, msg_taskbar_created_, MSGFLT_ALLOW, nullptr);
        }
        EnsureTrayIconWithRetry();
        SyncGlobalSummonHotkey();
        quicksearch::QuickSearchCallbacks qcbs;
        qcbs.get_file_index = [this]() -> const core::BlkIndex* {
            if (index_building_) return nullptr;
            std::lock_guard<std::mutex> blk_lk(blk_index_mutex_);
            return blk_index_.IsOpen() ? &blk_index_ : nullptr;
        };
        qcbs.on_expand_to_blink = [this](const std::wstring& q) {
            if (!IsBlinkDefaultFileManager()) {
                quicksearch::OpenSystemDefaultFileManager(q);
                return;
            }
            wchar_t self_exe[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH) > 0) {
                const std::wstring params = q.empty()
                    ? std::wstring(L"--new-window")
                    : (L"--new-window --search \"" + q + L"\"");
                ShellExecuteW(nullptr, L"open", self_exe, params.c_str(), nullptr, SW_SHOWNORMAL);
            } else {
                ExpandFromQuickSearch(q);
            }
        };
        qcbs.on_open_in_folder = [this](const std::wstring& target) {
            if (!IsBlinkDefaultFileManager()) {
                const std::wstring params = L"/select,\"" + target + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
                return;
            }
            wchar_t self_exe[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH) > 0) {
                const std::wstring params = L"--new-window --select \"" + target + L"\"";
                ShellExecuteW(nullptr, L"open", self_exe, params.c_str(), nullptr, SW_SHOWNORMAL);
            } else {
                RevealTargetInBlink(target);
            }
        };
        quick_search_bar_.Initialize(instance, settings_.theme, palette_, std::move(qcbs));
    }
    RegisterOleDropTarget();
    // Heavy background init (ShareServer, ShellMenuBridge, WinFsp auto-mount, BLK index)
    // is deferred to kMsgPostInit AFTER Frame 0 is presented so windows open instantaneously!
    if (false && !opts_.measure_startup) {
        if (opts_.is_primary_instance) {
        shell_menu_bridge_.Prewarm();
        const std::wstring rcache_dir = core::ResolveRemoteFileCacheDir(settings_);
        const int rcache_days = std::clamp(settings_.remote_cache_days, 1, 7);
        pool_.Post(core::TaskLane::BackgroundUi, [rcache_dir, rcache_days]() {
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((rcache_dir + L"\\*").c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) return;
            FILETIME now_ft{};
            GetSystemTimeAsFileTime(&now_ft);
            const uint64_t now_100ns = (static_cast<uint64_t>(now_ft.dwHighDateTime) << 32) | now_ft.dwLowDateTime;
            const uint64_t max_age = static_cast<uint64_t>(rcache_days) * 86400ULL * 10000000ULL;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                const uint64_t f_100ns = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
                if (now_100ns > f_100ns && (now_100ns - f_100ns) > max_age) {
                    DeleteFileW((rcache_dir + L"\\" + fd.cFileName).c_str());
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        });
        if (!settings_.auto_mount_remotes.empty() && remote::IsWinFspAvailable()) {
            const auto saved_mounts = settings_.auto_mount_remotes;
            const auto saved_remotes = remotes_;
            pool_.Post(core::TaskLane::BackgroundUi, [this, saved_mounts, saved_remotes]() {
                bool any_ok = false;
                for (const auto& [pname, pref_drv] : saved_mounts) {
                    for (const auto& prof : saved_remotes) {
                        if (prof.name == pname &&
                            (prof.protocol == remote::RemoteProtocol::WebDav ||
                             prof.protocol == remote::RemoteProtocol::Sftp)) {
                            std::wstring actual_drv;
                            if (remote::MountRemoteDrive(prof, actual_drv, nullptr, pref_drv)) {
                                any_ok = true;
                            }
                            break;
                        }
                    }
                }
                if (any_ok) QueryDrivesAsync();
            });
        }
        }
    }
    if (opts_.is_primary_instance) {
        AddClipboardFormatListener(hwnd_);
        remote::SetRemoteEditSyncCallback(&BlinkWindow::BroadcastRemoteEditSyncEvent);
        HWND target_hwnd = hwnd_;
        remote::SetSshHostKeyPromptCallback(
            [this, target_hwnd](const std::wstring& endpoint,
                                uint16_t port,
                                const std::wstring& fingerprint,
                                const std::wstring& old_fingerprint,
                                bool changed) -> bool {
                if (shutting_down_.load(std::memory_order_relaxed) || !target_hwnd || !IsWindow(target_hwnd)) {
                    return false;
                }
                std::wstring msg;
                if (changed) {
                    msg = L"警告：SFTP 服务器主机密钥已变更！这可能表示中间人攻击或服务器已重装系统。\n\n"
                          L"服务器：" + endpoint + L":" + std::to_wstring(port) + L"\n"
                          L"原指纹：" + old_fingerprint + L"\n"
                          L"新指纹：" + fingerprint + L"\n\n"
                          L"是否信任新指纹并继续连接？";
                } else {
                    msg = L"首次连接到此 SFTP 服务器，请确认主机密钥指纹：\n\n"
                          L"服务器：" + endpoint + L":" + std::to_wstring(port) + L"\n"
                          L"指纹：" + fingerprint + L"\n\n"
                          L"确认信任并保存到 known_hosts 吗？";
                }
                const UINT flags = MB_YESNO | MB_TOPMOST |
                                   (changed ? (MB_ICONWARNING | MB_DEFBUTTON2) : MB_ICONQUESTION);

                const DWORD ui_tid = GetWindowThreadProcessId(target_hwnd, nullptr);
                if (GetCurrentThreadId() == ui_tid) {
                    return MessageBoxW(target_hwnd, msg.c_str(), L"Blink — SSH 主机密钥验证", flags) == IDYES;
                }

                auto req = std::make_shared<SshHostKeyUiReq>();
                req->msg = std::move(msg);
                req->flags = flags;
                auto* heap_ref = new std::shared_ptr<SshHostKeyUiReq>(req);
                if (!PostMessageW(target_hwnd, kMsgSshHostKeyPrompt, 0, reinterpret_cast<LPARAM>(heap_ref))) {
                    delete heap_ref;
                    return false;
                }
                std::unique_lock<std::mutex> lk(req->mu);
                while (!req->done) {
                    if (shutting_down_.load(std::memory_order_relaxed) || !IsWindow(target_hwnd)) {
                        return false;
                    }
                    req->cv.wait_for(lk, std::chrono::milliseconds(100));
                }
                return req->approved;
            });
    }
    InitTextFormats();
    if (opts_.has_shared_state && opts_.shared_logo_bmp) {
        app_logo_bmp_ = opts_.shared_logo_bmp;
    } else {
        app_logo_bmp_ = ui::LoadBitmapFromResource(host_.Context(), instance, 101);
    }
    if (opts_.has_shared_state) {
        wallpaper_bmp_ = opts_.shared_wallpaper_bmp;
        locate_badge_bmp_ = opts_.shared_locate_badge_bmp;
    } else {
        ReloadWallpaperBitmap();
        ReloadLocateBadgeBitmap();
    }
    {
        HWND bridge_target = hwnd_;
        shell_select_bridge_.Initialize(
            bridge_target,
            [this, bridge_target](const std::wstring& folder_path, std::vector<std::wstring> selected_paths) {
                if (shutting_down_.load(std::memory_order_relaxed) || selected_paths.empty()) return;
                {
                    std::lock_guard<std::mutex> lk(data_mutex_);
                    pending_shell_select_folder_ = folder_path;
                    pending_shell_select_paths_ = std::move(selected_paths);
                }
                if (bridge_target) PostMessageW(bridge_target, kMsgShellSelectItems, 0, 0);
            });
    }
    RefreshTheme(false);

    if (opts_.has_initial_view_mode && !tabs_.empty()) {
        tabs_[0].panes[0].view_mode = opts_.initial_view_mode;
    }
    // Kick off directory enumeration BEFORE ShowGlassWindow so listing runs in parallel with Frame 0!
    if (!opts_.bench_dir.empty()) {
        NavigatePane(0, 0, opts_.bench_dir, true);
    } else if (!opts_.initial_search.empty()) {
        global_search_mode_ = true;
        RunGlobalSearch(opts_.initial_search);
    } else if (!opts_.initial_select.empty()) {
        std::wstring parent_dir, leaf_name;
        if (core::SplitRevealTarget(opts_.initial_select, parent_dir, leaf_name) && !leaf_name.empty()) {
            RevealTargetsInPane(0, 0, parent_dir, {leaf_name}, true);
        } else {
            NavigatePane(0, 0, parent_dir.empty() ? opts_.initial_select : parent_dir, true);
        }
    } else if (opts_.initial_remote_idx >= 0 && opts_.initial_remote_idx < static_cast<int>(remotes_.size())) {
        BrowseRemoteProfileInPane(0, 0, opts_.initial_remote_idx, opts_.initial_remote_dir, true);
    } else if (!opts_.initial_path.empty()) {
        NavigatePane(0, 0, opts_.initial_path, true);
    }
    if (opts_.has_initial_view_mode && !tabs_.empty()) {
        tabs_[0].panes[0].view_mode = opts_.initial_view_mode;
    }

    if (opts_.start_minimized) {
        ShowWindow(hwnd_, SW_HIDE);
    } else if (opts_.measure_startup) {
        Render();
        ShowWindow(hwnd_, cmd_show);
        UpdateWindow(hwnd_);
    } else {
        ui::ShowGlassWindow(hwnd_, cmd_show, [this]() { Render(); }, &host_);
    }
    if (!is_spare_) {
        SyncShellSelectFolder(true);
        PostMessageW(hwnd_, kMsgPostInit, 0, 0);
    }
    if (!is_spare_ && !opts_.start_minimized && !settings_.default_fm_prompted &&
        !opts_.measure_startup && opts_.bench_dir.empty() && !is_default_fm_) {
        PostMessageW(hwnd_, kMsgFirstRunPrompt, 0, 0);
    }
    if (opts_.is_primary_instance && !opts_.start_minimized &&
        !opts_.measure_startup && opts_.bench_dir.empty() && settings_.auto_check_update) {
        CheckForUpdatesAsync(false);
    }
    return true;
}

int BlinkWindow::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK BlinkWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    BlinkWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<BlinkWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<BlinkWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
    if (!core::IsFullLogEnabled() && !remote::IsMountDebugLogEnabled()) return self->WndProc(msg, wp, lp);
    const wchar_t* scope_name = L"WndProc";
    switch (msg) {
        case WM_PAINT: scope_name = L"WM_PAINT"; break;
        case WM_LBUTTONDOWN: scope_name = L"WM_LBUTTONDOWN"; break;
        case WM_LBUTTONDBLCLK: scope_name = L"WM_LBUTTONDBLCLK"; break;
        case WM_RBUTTONDOWN: scope_name = L"WM_RBUTTONDOWN"; break;
        case WM_RBUTTONUP: scope_name = L"WM_RBUTTONUP"; break;
        case WM_KEYDOWN: scope_name = L"WM_KEYDOWN"; break;
        case WM_TIMER: scope_name = L"WM_TIMER"; break;
        case WM_COPYDATA: scope_name = L"WM_COPYDATA"; break;
        case kMsgListingReady: scope_name = L"kMsgListingReady"; break;
        case kMsgThumbReady: scope_name = L"kMsgThumbReady"; break;
        case kMsgDeferredShellLaunch: scope_name = L"kMsgDeferredShellLaunch"; break;
        case kMsgWallpaperFrame: scope_name = L"kMsgWallpaperFrame"; break;
        case kMsgTransferDone: scope_name = L"kMsgTransferDone"; break;
        case kMsgRemoteClipboard: scope_name = L"kMsgRemoteClipboard"; break;
        case kMsgRemoteMutated: scope_name = L"kMsgRemoteMutated"; break;
        default: break;
    }
    core::UiScopeGuard ui_guard(scope_name);
    const ULONGLONG t0 = GetTickCount64();
    const LRESULT res = self->WndProc(msg, wp, lp);
    const ULONGLONG dt = GetTickCount64() - t0;
    if (dt >= 50 && msg != WM_SYSCOMMAND && msg != WM_NCLBUTTONDOWN && msg != WM_ENTERSIZEMOVE) {
        const std::wstring slow_msg = std::wstring(L"UI WndProc slow scope=") + scope_name +
            L" msg=" + std::to_wstring(msg) + L" dt=" + std::to_wstring(dt) + L"ms";
        if (core::IsFullLogEnabled()) core::LogLine(L"UI", slow_msg);
        else remote::AppendMountDebugLog(slow_msg);
    }
    return res;
}

LRESULT CALLBACK BlinkWindow::StaticEditProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<BlinkWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self && msg == WM_KEYDOWN) {
        if (self->edit_mode_ == EditOverlayMode::CommandPalette) {
            if (wp == VK_DOWN) { ++self->cmd_palette_sel_; self->Render(); return 0; }
            if (wp == VK_UP) { self->cmd_palette_sel_ = std::max(0, self->cmd_palette_sel_ - 1); self->Render(); return 0; }
        }
        if (wp == VK_RETURN) {
            self->CommitEditOverlay(true);
            return 0;
        }
        if (wp == VK_ESCAPE) {
            self->CommitEditOverlay(false);
            return 0;
        }
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            SendMessageW(hwnd, EM_SETSEL, 0, -1);
            self->Render();
            return 0;
        }
        if (IsInlineItemEditMode(self->edit_mode_)) {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
            const uint32_t vku = static_cast<uint32_t>(wp);
            const bool is_cycle_key =
                (vku == VK_F2 && !ctrl && !shift && !alt) ||
                core::MatchesShortcut(self->settings_, "rename", vku, ctrl, shift, alt);
            if (is_cycle_key || (ctrl && !shift && !alt && (vku == 'N' || vku == 'E'))) {
                wchar_t ebuf[1024]{};
                const int elen = GetWindowTextW(hwnd, ebuf, static_cast<int>(std::size(ebuf)));
                const std::wstring_view etext(ebuf, static_cast<size_t>(std::max(0, elen)));
                const bool is_dir = self->rename_target_is_dir_;
                size_t ns = 0, ne = etext.size();
                if (is_cycle_key) {
                    DWORD cs = 0, ce = 0;
                    SendMessageW(hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&cs), reinterpret_cast<LPARAM>(&ce));
                    core::ComputeNextRenameSelectionRange(etext, is_dir, cs, ce, ns, ne);
                } else if (vku == 'N') {
                    ns = 0;
                    ne = core::ComputeRenameStemLength(etext, is_dir);
                } else {
                    const size_t sl = core::ComputeRenameStemLength(etext, is_dir);
                    ns = (sl + 1 < etext.size()) ? (sl + 1) : 0;
                    ne = etext.size();
                }
                SendMessageW(hwnd, EM_SETSEL, static_cast<WPARAM>(ns), static_cast<LPARAM>(ne));
                self->Render();
                return 0;
            }
        }
    }
    if (self && msg == WM_CHAR &&
        (wp == 1 || ((wp == 5 || wp == 14) && IsInlineItemEditMode(self->edit_mode_)))) {
        return 0; // Suppress Ctrl+A / Ctrl+E / Ctrl+N beep
    }
    if (self && msg == WM_KILLFOCUS) {
        const HWND new_focus = reinterpret_cast<HWND>(wp);
        const bool focus_stayed_in_window =
            (new_focus != nullptr) &&
            (new_focus == self->hwnd_ || GetAncestor(new_focus, GA_ROOT) == self->hwnd_);
        if (focus_stayed_in_window || !IsInlineItemEditMode(self->edit_mode_)) {
            self->CommitEditOverlay(IsAutoCommitOnBlurMode(self->edit_mode_));
        }
    }
    const LRESULT res = (self && self->orig_edit_proc_)
        ? CallWindowProcW(self->orig_edit_proc_, hwnd, msg, wp, lp)
        : DefWindowProcW(hwnd, msg, wp, lp);

    if (self) {
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK ||
            (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON))) {
            self->Render();
        } else if (msg == WM_CHAR || msg == WM_KEYDOWN || msg == WM_KEYUP ||
                   msg == WM_PASTE || msg == WM_CUT || msg == WM_CLEAR || msg == WM_UNDO ||
                   msg == WM_LBUTTONUP || msg == EM_SETSEL ||
                   msg == WM_IME_COMPOSITION || msg == WM_IME_ENDCOMPOSITION) {
            PostMessageW(self->hwnd_, kMsgEditRedraw, 0, 0);
        }
    }
    return res;
}

namespace {
UINT GetForceExitAllMsg() {
    static const UINT m = RegisterWindowMessageW(L"BlinkV2ForceExitAll");
    return m;
}
} // namespace

LRESULT BlinkWindow::WndProc(UINT msg, WPARAM wp, LPARAM lp) {
    if (msg != 0 && msg == GetForceExitAllMsg()) {
        force_exit_ = true;
        DestroyWindow(hwnd_);
        return 0;
    }
    switch (msg) {
        case WM_NCCALCSIZE:
            return OnNcCalcSize(wp, lp);
        case WM_NCHITTEST:
            return OnNcHitTest({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize = {820, 520};
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) OnSize(LOWORD(lp), HIWORD(lp));
            return 0;
        case WM_DPICHANGED: {
            const auto* s = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd_, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            host_.Resize(static_cast<uint32_t>(std::max<LONG>(1, rc.right - rc.left)),
                         static_cast<uint32_t>(std::max<LONG>(1, rc.bottom - rc.top)),
                         static_cast<float>(HIWORD(wp)));
            Render();
            return 0;
        }
        case WM_SETTINGCHANGE:
            RefreshTheme(false);
            Render();
            return 0;
        case WM_NCACTIVATE:
            if (wp == FALSE) {
                UpdateFocusBackdropState(false, nullptr);
            } else {
                UpdateFocusBackdropState(true, nullptr);
            }
            // Keep official Win11 Mica / Mica Alt / Acrylic alive when unfocused unless
            // a maximized or fullscreen window took focus!
            return DefWindowProcW(hwnd_, msg, inactive_opaque_ ? wp : TRUE, lp);
        case WM_ACTIVATE:
            UpdateFocusBackdropState(LOWORD(wp) != WA_INACTIVE, reinterpret_cast<HWND>(lp));
            if (LOWORD(wp) == WA_INACTIVE && ctx_menu_.open) {
                ctx_menu_.Close();
                Render();
            } else if (LOWORD(wp) == WA_ACTIVE && IsInlineItemEditMode(edit_mode_) && edit_hwnd_) {
                SetFocus(edit_hwnd_);
            }
            return 0;
        case WM_NCLBUTTONDOWN:
        case WM_NCRBUTTONDOWN:
            if (ctx_menu_.open) {
                ctx_menu_.Close();
                Render();
            }
            return DefWindowProcW(hwnd_, msg, wp, lp);
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                const bool on_grip = resizing_sidebar_ || (resizing_col_ >= 0) ||
                    (hovered_hit_ >= 0 && hovered_hit_ < static_cast<int>(hits_.size()) &&
                     (hits_[static_cast<size_t>(hovered_hit_)].kind == HitKind::ColResizeGrip ||
                      hits_[static_cast<size_t>(hovered_hit_)].kind == HitKind::SidebarResizeGrip));
                if (on_grip) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            return DefWindowProcW(hwnd_, msg, wp, lp);
        case WM_COMMAND:
            if (HIWORD(wp) == EN_CHANGE && reinterpret_cast<HWND>(lp) == edit_hwnd_) {
                if (edit_mode_ == EditOverlayMode::FilterBox) {
                    wchar_t buf[512]{};
                    GetWindowTextW(edit_hwnd_, buf, static_cast<int>(std::size(buf)));
                    if (global_search_mode_) {
                        RunGlobalSearch(buf);
                    } else {
                        tabs_[static_cast<size_t>(active_tab_)].Active().SetFilter(buf);
                        Render();
                    }
                } else if (edit_mode_ == EditOverlayMode::AddressBar ||
                           IsInlineItemEditMode(edit_mode_) ||
                           edit_mode_ == EditOverlayMode::CommandPalette) {
                    if (edit_mode_ == EditOverlayMode::CommandPalette) cmd_palette_sel_ = 0;
                    Render();
                }
            }
            return 0;
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            const COLORREF bg = palette_.is_dark ? RGB(34, 37, 44) : RGB(248, 250, 253);
            const COLORREF fg = palette_.is_dark ? RGB(244, 246, 250) : RGB(22, 24, 28);
            SetTextColor(hdc, fg);
            SetBkColor(hdc, bg);
            static HBRUSH dark_br = CreateSolidBrush(RGB(34, 37, 44));
            static HBRUSH light_br = CreateSolidBrush(RGB(248, 250, 253));
            return reinterpret_cast<LRESULT>(palette_.is_dark ? dark_br : light_br);
        }
        case WM_MOUSEMOVE: {
            const float sc = 96.0f / host_.Dpi();
            OnMouseMove(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            return 0;
        }
        case WM_MOUSELEAVE:
            OnMouseLeave();
            return 0;
        case WM_CAPTURECHANGED:
            if (resizing_sidebar_) {
                resizing_sidebar_ = false;
                core::SaveSettings(settings_);
                Render();
            }
            if (dragging_tab_ >= 0) {
                dragging_tab_ = -1;
                tab_drag_moved_ = false;
                HideTabGhost();
                Render();
            }
            return 0;
        case WM_MOVING:
            UpdateTabMergeHintDuringMove();
            return DefWindowProcW(hwnd_, msg, wp, lp);
        case WM_EXITSIZEMOVE:
            if (merge_hint_active_) {
                merge_hint_active_ = false;
                status_toast_.clear();
            }
            TryMergeIntoOtherBlinkWindow();
            return 0;
        case kMsgExternalOpen:
            DrainPendingExternalRequests();
            return 0;
        case kMsgPostInit:
            RunPostFirstFrameInit();
            return 0;
        case WM_LBUTTONDOWN: {
            const float sc = 96.0f / host_.Dpi();
            OnLButtonDown(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            return 0;
        }
        case WM_LBUTTONUP: {
            const float sc = 96.0f / host_.Dpi();
            OnLButtonUp(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            const float sc = 96.0f / host_.Dpi();
            OnLButtonDblClk(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            return 0;
        }
        case WM_RBUTTONUP: {
            const float sc = 96.0f / host_.Dpi();
            OnRButtonUp(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            return 0;
        }
        case WM_MBUTTONUP: {
            const float sc = 96.0f / host_.Dpi();
            OnMButtonUp(GET_X_LPARAM(lp) * sc, GET_Y_LPARAM(lp) * sc);
            return 0;
        }
        case WM_XBUTTONUP:
            if (HIWORD(wp) == XBUTTON1) GoBack();
            else if (HIWORD(wp) == XBUTTON2) GoForward();
            return TRUE;
        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd_, &pt);
            const float sc = 96.0f / host_.Dpi();
            OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wp), pt.x * sc, pt.y * sc);
            return 0;
        }
        case WM_KEYDOWN:
            OnKeyDown(wp);
            return 0;
        case WM_SYSKEYDOWN:
            if (wp == VK_LEFT) { GoBack(); return 0; }
            if (wp == VK_RIGHT) { GoForward(); return 0; }
            if (wp == VK_UP) { GoUp(); return 0; }
            if (wp == VK_RETURN) {
                OpenPropertiesForActiveSelection();
                return 0;
            }
            return DefWindowProcW(hwnd_, msg, wp, lp);
        case WM_DEVICECHANGE: {
            if (wp == DBT_DEVICEQUERYREMOVE || wp == DBT_DEVICEREMOVEPENDING ||
                wp == DBT_DEVICEREMOVECOMPLETE) {
                const auto* hdr = reinterpret_cast<const DEV_BROADCAST_HDR*>(lp);
                if (hdr && hdr->dbch_devicetype == DBT_DEVTYP_VOLUME) {
                    const auto* vol = reinterpret_cast<const DEV_BROADCAST_VOLUME*>(lp);
                    DWORD mask = vol->dbcv_unitmask;
                    for (int i = 0; i < 26; ++i) {
                        if (mask & (1u << i)) {
                            ReleaseDriveHandles(static_cast<wchar_t>(L'A' + i));
                        }
                    }
                }
                if (wp == DBT_DEVICEREMOVECOMPLETE) {
                    QueryDrivesAsync();
                }
                return TRUE;
            }
            if (wp == DBT_DEVICEARRIVAL) {
                QueryDrivesAsync();
                return TRUE;
            }
            return TRUE;
        }
        case WM_HOTKEY:
            if (static_cast<int>(wp) == kGlobalSummonHotkeyId) {
                HandleGlobalSummonHotkey();
                return 0;
            }
            if (static_cast<int>(wp) == kQuickSearchHotkeyId) {
                quick_search_bar_.Toggle();
                return 0;
            }
            break;
        case WM_TIMER:
            if (wp == kSpareWarmTimerId) {
                KillTimer(hwnd_, kSpareWarmTimerId);
                PrewarmSpareWindow();
                return 0;
            }
            if (wp == kClipDebounceTimerId) {
                KillTimer(hwnd_, kClipDebounceTimerId);
                HandleDebouncedLocalClipboard();
                return 0;
            }
            if (wp == kCtxMenuAimTimerId) {
                if (!ctx_menu_.open) {
                    SyncCtxMenuAimTimer();
                    return 0;
                }
                if (ctx_menu_.FlushExpiredAimSwitch()) {
                    Render();
                }
                SyncCtxMenuAimTimer();
                return 0;
            }
            if (wp == kTrayRetryTimerId) {
                InitTrayIcon();
                if (tray_added_) {
                    KillTimer(hwnd_, kTrayRetryTimerId);
                    tray_retry_timer_active_ = false;
                } else if (++tray_retry_count_ >= 20) {
                    KillTimer(hwnd_, kTrayRetryTimerId);
                    tray_retry_timer_active_ = false;
                    // Safety fallback: if Windows shell tray never initialized after 30s during --minimized boot,
                    // reveal the window rather than leaving an unreachable invisible background process!
                    if (opts_.start_minimized && !IsWindowVisible(hwnd_)) {
                        WakeWindowToFront();
                    }
                }
                return 0;
            }
            OnTimer(wp);
            return 0;
        case kMsgDrivesReady:
            Render();
            return 0;
        case kMsgListingReady:
            DrainListingResults();
            return 0;
        case kMsgIndexReady:
            if (wp == 2 && settings_.show_folder_sizes && active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
                auto& ws_i = tabs_[static_cast<size_t>(active_tab_)];
                for (int p = 0; p < (ws_i.split_mode ? 2 : 1); ++p) {
                    SchedulePaneFolderSizes(active_tab_, p);
                }
            }
            if (wp == 1 || wp == 2) {
                Render();
                return 0;
            }
            index_building_ = false;
            LoadIndexAsync();
            Render();
            return 0;
        case kMsgEditRedraw:
            if (edit_mode_ != EditOverlayMode::None) Render();
            return 0;
        case kMsgFirstRunPrompt:
            if (!settings_.default_fm_prompted) {
                settings_.default_fm_prompted = true;
                core::SaveSettings(settings_);
                bool want_default_fm = !is_default_fm_;
                bool want_autostart = !IsBlinkAutoStartEnabled();
                bool want_shortcut = true;
                if (ShowFirstRunDialog(hwnd_, settings_.theme, palette_, want_default_fm, want_autostart, want_shortcut)) {
                    std::wstring msg1, msg2;
                    settings_.prefer_default_fm = want_default_fm;
                    settings_.prefer_default_fm_set = true;
                    core::SaveSettings(settings_);
                    if (want_default_fm) {
                        SetBlinkDefaultFileManager(true, !want_autostart, &msg1);
                        is_default_fm_ = IsBlinkDefaultFileManager();
                    }
                    if (want_autostart) {
                        SetBlinkAutoStart(true, &msg2, want_default_fm);
                    }
                    if (want_shortcut && PromptCreateDesktopShortcutAndRelocate()) {
                        return 0;
                    }
                    if (want_shortcut) {
                        status_toast_ = L"已创建桌面快捷方式 Blink 并应用首次启动设置";
                    } else if (want_default_fm && want_autostart) {
                        status_toast_ = L"已设为默认文件管理器并开启开机自启（静默托盘）";
                    } else if (!msg1.empty()) {
                        status_toast_ = msg1;
                    } else if (!msg2.empty()) {
                        status_toast_ = msg2;
                    }
                    Render();
                }
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            Render();
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case kMsgSidebarTreeReady:
            DrainSidebarTreeResults();
            return 0;
        case kMsgFolderSizesReady:
            DrainFolderSizeResults();
            return 0;
        case kMsgDeferredShellLaunch:
            DrainDeferredShellLaunches();
            return 0;
        case kMsgShellLaunchToast: {
            std::wstring msg_toast;
            {
                std::lock_guard<std::mutex> lk(data_mutex_);
                msg_toast = std::move(pending_launch_toast_);
            }
            if (!msg_toast.empty()) {
                status_toast_ = std::move(msg_toast);
                Render();
            }
            return 0;
        }
        case kMsgDirChanged: {
            const int p = static_cast<int>(wp);
            if (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size()) && p >= 0 && p <= 1) {
                if (IsInlineItemEditMode(edit_mode_) && inline_edit_tab_ == active_tab_ && inline_edit_pane_ == p) {
                    deferred_watcher_refresh_[p] = true;
                    return 0;
                }
                const auto& pane = tabs_[static_cast<size_t>(active_tab_)].panes[p];
                if (!pane.IsRemote() && !pane.current_path.empty() && !pane.is_search_view && !pane.is_loading) {
                    RefreshExpandedSidebarNodesForLocalDir(pane.current_path);
                    NavigatePane(active_tab_, p, pane.current_path, false);
                }
            }
            return 0;
        }
        case kMsgTransferDone: {
            if (wp == 0 || wp == 2) {
                transfer_active_ = false;
                transfer_cancel_.store(false);
                transfer_done_bytes_.store(0);
                transfer_total_bytes_.store(0);
            }
            std::wstring reveal_after;
            std::wstring side_refresh_local;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                status_toast_ = transfer_result_toast_;
                transfer_result_toast_.clear();
                reveal_after = std::move(pending_reveal_after_transfer_);
                pending_reveal_after_transfer_.clear();
                side_refresh_local = std::move(pending_sidebar_refresh_local_);
                pending_sidebar_refresh_local_.clear();
            }
            if (!side_refresh_local.empty()) {
                folder_size_cache_.InvalidatePathAndAncestors(side_refresh_local);
                RefreshExpandedSidebarNodesForLocalDir(side_refresh_local);
            }
            RefreshRemoteManagerDialogIfOpen(status_toast_);
            if (!reveal_after.empty()) {
                RefreshExpandedSidebarNodesForLocalDir(core::ParentDirectoryPath(reveal_after));
                RevealTargetInBlink(reveal_after);
            } else if (wp == 0 && active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
                RefreshAllLocalAndRecyclePanes();
                auto& ws = tabs_[static_cast<size_t>(active_tab_)];
                for (int p = 0; p < (ws.split_mode ? 2 : 1); ++p) {
                    if (IsPaneRemote(ws.panes[p])) {
                        RefreshExpandedSidebarNodesForRemoteDir(ws.panes[p].remote_idx, ws.panes[p].remote_dir);
                        BrowseRemoteProfileInPane(active_tab_, p, ws.panes[p].remote_idx, ws.panes[p].remote_dir, false);
                    }
                }
            }
            Render();
            return 0;
        }
        case kMsgLanPeersReady: {
            lan_scanning_ = false;
            std::vector<remote::LanPeerInfo> peers_snap;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                peers_snap = lan_peers_;
            }
            size_t migrated_cnt = 0;
            for (const auto& peer : peers_snap) {
                if (peer.device_id.empty()) continue;
                for (auto& prof : remotes_) {
                    if (!prof.device_id.empty() && prof.device_id == peer.device_id) {
                        if (MigrateRemoteProfileToPeer(prof, peer)) {
                            ++migrated_cnt;
                        }
                    }
                }
            }
            if (migrated_cnt > 0) {
                remote::SaveRemoteProfiles(remotes_);
                core::SaveSettings(settings_);
                RefreshRemoteManagerDialogIfOpen(L"已自动同步局域网设备变更后的 IP / 端口");
            }
            const size_t cnt = peers_snap.size();
            if (cnt > 0) {
                status_toast_ = L"局域网发现 " + std::to_wstring(cnt) + L" 台已开启共享的 Blink 设备" +
                    (migrated_cnt > 0 ? (L"（已自动迁移 " + std::to_wstring(migrated_cnt) + L" 项连接地址）") : L"");
            } else {
                status_toast_ = L"未在局域网内发现开启共享的 Blink 设备";
            }
            Render();
            return 0;
        }
        case kMsgSshHostKeyPrompt: {
            auto* holder = reinterpret_cast<std::shared_ptr<SshHostKeyUiReq>*>(lp);
            if (holder) {
                std::shared_ptr<SshHostKeyUiReq> req = std::move(*holder);
                delete holder;
                if (req) {
                    bool ok = false;
                    if (!shutting_down_.load(std::memory_order_relaxed) && hwnd_ && IsWindow(hwnd_)) {
                        ok = (MessageBoxW(hwnd_, req->msg.c_str(), L"Blink — SSH 主机密钥验证", req->flags) == IDYES);
                    }
                    {
                        std::lock_guard<std::mutex> lk(req->mu);
                        req->approved = ok;
                        req->done = true;
                    }
                    req->cv.notify_all();
                }
            }
            return 0;
        }
        case kMsgTransferConflictPrompt: {
            auto* holder = reinterpret_cast<std::shared_ptr<TransferConflictUiReq>*>(lp);
            if (holder) {
                std::shared_ptr<TransferConflictUiReq> req = std::move(*holder);
                delete holder;
                if (req) {
                    ops::ConflictResolution res{ops::ConflictAction::Cancel, false};
                    if (!shutting_down_.load(std::memory_order_relaxed) &&
                        !transfer_cancel_.load(std::memory_order_relaxed) &&
                        hwnd_ && IsWindow(hwnd_)) {
                        res = ShowBlinkConflictDialog(hwnd_, req->info, settings_.theme, palette_);
                    }
                    {
                        std::lock_guard<std::mutex> lk(req->mu);
                        req->result = res;
                        req->done = true;
                    }
                    req->cv.notify_all();
                }
            }
            return 0;
        }
        case kMsgRemoteAuthPrompt: {
            if (auth_prompt_open_ || shutting_down_.load(std::memory_order_relaxed)) return 0;
            int ridx = -1, t_idx = -1, p_idx = -1;
            std::wstring rdir, reason;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                ridx = pending_auth_remote_idx_;
                t_idx = pending_auth_tab_idx_;
                p_idx = pending_auth_pane_idx_;
                rdir = pending_auth_remote_dir_;
                reason = pending_auth_reason_;
                pending_auth_remote_idx_ = -1;
            }
            if (ridx < 0 || ridx >= static_cast<int>(remotes_.size())) return 0;
            auth_prompt_open_ = true;
            status_toast_ = reason.empty() ? L"远端身份认证失败，请输入用户名和密码" : reason;
            Render();

            const auto old_prof = remotes_[static_cast<size_t>(ridx)];
            auto edited = old_prof;
            const bool accepted = ShowAddRemoteConnectionDialog(hwnd_, edited, true, settings_.theme, palette_);
            auth_prompt_open_ = false;
            if (accepted) {
                if (edited.device_id.empty()) edited.device_id = old_prof.device_id;
                if (old_prof.endpoint != edited.endpoint || old_prof.username != edited.username) {
                    remote::DeleteRemoteCredential(remote::CredentialKeyForProfile(old_prof));
                }
                remote::RemoveCachedProfileDirs(old_prof);
                remote::RemoveCachedProfileDirs(edited);
                remote::MigrateWatchedRemoteEditsProfile(old_prof, edited, ridx);
                remotes_[static_cast<size_t>(ridx)] = edited;
                remote::SaveRemoteProfiles(remotes_);
                remote::TriggerImmediateRemoteEditSync();
                status_toast_ = L"已更新凭据，正在重新连接：" + edited.name;
                RefreshRemoteManagerDialogIfOpen(status_toast_);
                if (rdir == L"__BG_EDIT_SYNC__") {
                    for (size_t ti = 0; ti < tabs_.size(); ++ti) {
                        const int pane_cnt = tabs_[ti].split_mode ? 2 : 1;
                        for (int pi = 0; pi < pane_cnt; ++pi) {
                            if (tabs_[ti].panes[pi].remote_idx == ridx) {
                                const std::wstring pdir = tabs_[ti].panes[pi].remote_dir;
                                BrowseRemoteProfileInPane(static_cast<int>(ti), pi, ridx,
                                                          pdir.empty() ? L"/" : pdir, false);
                            }
                        }
                    }
                    Render();
                } else if (t_idx >= 0 && t_idx < static_cast<int>(tabs_.size()) && (p_idx == 0 || p_idx == 1) &&
                           tabs_[static_cast<size_t>(t_idx)].panes[p_idx].remote_idx == ridx) {
                    const std::wstring target_dir = rdir.empty()
                        ? tabs_[static_cast<size_t>(t_idx)].panes[p_idx].remote_dir
                        : rdir;
                    BrowseRemoteProfileInPane(t_idx, p_idx, ridx, target_dir.empty() ? L"/" : target_dir, false);
                } else {
                    BrowseRemoteProfile(ridx, edited.remote_root.empty() ? L"/" : edited.remote_root);
                }
            } else {
                Render();
            }
            return 0;
        }
        case WM_CLIPBOARDUPDATE: {
            if (share_cfg_.clipboard_sync_enabled && !shutting_down_.load(std::memory_order_relaxed)) {
                // 100ms debounce coalesces multi-stage clipboard commits (e.g. Win+Shift+S Snipping Tool)
                SetTimer(hwnd_, kClipDebounceTimerId, 100, nullptr);
            }
            return 0;
        }
        case kMsgRemoteClipboardImage: {
            std::wstring sender;
            std::string mime;
            uint32_t img_w = 0, img_h = 0;
            std::string img_bytes;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                sender = std::move(pending_remote_clip_img_sender_);
                mime = std::move(pending_remote_clip_img_mime_);
                img_w = pending_remote_clip_img_w_;
                img_h = pending_remote_clip_img_h_;
                img_bytes = std::move(pending_remote_clip_img_bytes_);
            }
            if (!img_bytes.empty()) {
                if (remote::WriteRemoteImageToWindowsClipboard(hwnd_, img_bytes.data(), img_bytes.size(), mime)) {
                    status_toast_ = L"已同步来自 " + (sender.empty() ? L"局域网设备" : sender) +
                                    L" 的截图 (" + std::to_wstring(img_w) + L"×" + std::to_wstring(img_h) + L")";
                    Render();
                }
            }
            return 0;
        }
        case kMsgRemotePreviewReady: {
            uint64_t rgen = 0;
            PreviewKind rkind = PreviewKind::Generic;
            std::wstring rpath, rtext, rimg;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                rgen = ready_remote_preview_gen_;
                rkind = ready_remote_preview_kind_;
                rpath = ready_remote_preview_full_path_;
                rtext = ready_remote_preview_text_;
                rimg = ready_remote_preview_img_file_;
            }
            if (show_preview_pane_ && rgen == preview_req_gen_ && preview_data_.full_path == rpath) {
                if (rkind == PreviewKind::Image && !rimg.empty() && host_.Context()) {
                    if (auto bmp = ui::LoadBitmapFromFile(host_.Context(), rimg)) {
                        const auto px = bmp->GetPixelSize();
                        preview_data_.kind = PreviewKind::Image;
                        preview_data_.image_w = px.width;
                        preview_data_.image_h = px.height;
                        preview_data_.image_bmp = std::move(bmp);
                        preview_data_.text_snippet.clear();
                        Render();
                    }
                } else if (rkind == PreviewKind::Text) {
                    preview_data_.kind = PreviewKind::Text;
                    preview_data_.text_snippet = std::move(rtext);
                    Render();
                }
            }
            return 0;
        }
        case kMsgShellSelectItems: {
            std::wstring folder;
            std::vector<std::wstring> paths;
            {
                std::lock_guard<std::mutex> lk(data_mutex_);
                folder = std::move(pending_shell_select_folder_);
                paths = std::move(pending_shell_select_paths_);
            }
            if (!paths.empty() && !is_spare_) {
                std::wstring parent_dir = core::ExpandLocalShortPath(folder);
                std::vector<std::wstring> leaves;
                leaves.reserve(paths.size());
                for (const auto& p : paths) {
                    std::wstring p_dir, p_leaf;
                    if (core::SplitRevealTarget(p, p_dir, p_leaf) && !p_leaf.empty()) {
                        if (parent_dir.empty()) parent_dir = p_dir;
                        leaves.push_back(std::move(p_leaf));
                    }
                }
                if (!parent_dir.empty() && !leaves.empty()) {
                    if (!IsWindowVisible(hwnd_)) {
                        ui::ShowGlassWindow(hwnd_, SW_SHOW, [this]() { Render(); }, &host_);
                    }
                    if (IsIconic(hwnd_)) {
                        ShowWindow(hwnd_, SW_RESTORE);
                    }
                    ForceWindowToForeground(hwnd_);
                    global_search_mode_ = false;
                    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
                    int target_p = ws.split_mode ? ws.active_pane : 0;
                    if (ws.split_mode &&
                        core::ToLowerFast(core::ExpandLocalShortPath(ws.panes[target_p].current_path)) != core::ToLowerFast(parent_dir) &&
                        core::ToLowerFast(core::ExpandLocalShortPath(ws.panes[1 - target_p].current_path)) == core::ToLowerFast(parent_dir)) {
                        target_p = 1 - target_p;
                        ws.active_pane = target_p;
                    }
                    RevealTargetsInPane(active_tab_, target_p, parent_dir, leaves, true);
                }
            }
            return 0;
        }
        case kMsgRemoteClipboard: {
            std::wstring sender, txt;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                sender = std::move(pending_remote_clip_sender_);
                txt = std::move(pending_remote_clip_text_);
            }
            if (!txt.empty()) {
                bool opened = false;
                for (int retry = 0; retry < 5; ++retry) {
                    if (OpenClipboard(hwnd_)) { opened = true; break; }
                    Sleep(12);
                }
                if (opened) {
                    EmptyClipboard();
                    const size_t bytes = (txt.size() + 1) * sizeof(wchar_t);
                    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
                        if (void* p = GlobalLock(h)) {
                            std::memcpy(p, txt.c_str(), bytes);
                            GlobalUnlock(h);
                            if (!SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
                        } else GlobalFree(h);
                    }
                    CloseClipboard();
                    status_toast_ = L"已同步来自 " + (sender.empty() ? L"局域网设备" : sender) + L" 的剪贴板";
                    Render();
                }
            }
            return 0;
        }
        case kMsgThumbReady:
            Render();
            return 0;
        case kMsgWallpaperFrame: {
            const float blur_sigma = (1.0f - std::clamp(settings_.wallpaper_clarity, 0.0f, 1.0f)) * 18.0f;
            if (animated_wallpaper_.SyncToHostAndBitmap(host_, wallpaper_bmp_, settings_.wallpaper_opacity, blur_sigma)) {
                Render();
            } else if (host_.HasVideoLayer()) {
                host_.UpdateVideoLayerLayout(animated_wallpaper_.OutputWidth(), animated_wallpaper_.OutputHeight(),
                                             settings_.wallpaper_opacity, blur_sigma);
            }
            return 0;
        }
        case kMsgRemoteMutated:
            ApplyRemoteMutations();
            return 0;
        case kMsgUpdateReady: {
            auto* res = reinterpret_cast<UpdateCheckResult*>(lp);
            const bool manual = (wp != 0);
            if (res) {
                if (res->ok && res->has_update) {
                    if (manual || (IsWindowVisible(hwnd_) && settings_.auto_check_update &&
                                   settings_.ignored_update_version != res->latest_version)) {
                        PromptInstallUpdate(*res);
                    }
                } else if (manual) {
                    const std::wstring msg = res->ok
                        ? (L"当前已是最新版本 Blink v" + std::wstring(kAppVersion))
                        : (res->error.empty() ? L"更新失败，请检查网络连接" : res->error);
                    status_toast_ = msg;
                    SetSettingsDialogToast(msg);
                    Render();
                }
                delete res;
            }
            return 0;
        }
        case kMsgMultiUpdateReady: {
            auto* rep = reinterpret_cast<MultiChannelUpdateReport*>(lp);
            if (rep) {
                SetSettingsDialogUpdateReport(*rep);
                const auto pref_ch = settings_.update_channel;
                const auto& pref_st = rep->ForChannel(pref_ch);
                const std::wstring ch_name = core::UpdateChannelDisplayName(pref_ch);

                core::UpdateChannel any_new_ch = pref_ch;
                const bool any_new = rep->AnyChannelHasUpdate(&any_new_ch);

                std::wstring toast_msg;
                if (pref_st.relation == UpdateVersionRelation::NewerAvailable && pref_st.result.ok) {
                    toast_msg = ch_name + L" 发现新版本 v" + pref_st.result.latest_version;
                    status_toast_ = toast_msg;
                    SetSettingsDialogToast(toast_msg);
                    Render();
                    PromptInstallUpdate(pref_st.result);
                } else {
                    if (pref_st.relation == UpdateVersionRelation::UpToDate) {
                        toast_msg = ch_name + L" 当前已是最新版本 v" + pref_st.result.latest_version;
                    } else if (pref_st.relation == UpdateVersionRelation::OlderThanCurrent) {
                        toast_msg = ch_name + L" 当前版本为 v" + pref_st.result.latest_version + L"（旧于当前运行版本）";
                    } else {
                        toast_msg = ch_name + L" 检测失败：" + (pref_st.result.error.empty() ? L"无法连接" : pref_st.result.error);
                    }
                    if (any_new) {
                        const auto& alt_st = rep->ForChannel(any_new_ch);
                        toast_msg += L"；" + std::wstring(core::UpdateChannelDisplayName(any_new_ch)) +
                               L" 发现新版 v" + alt_st.result.latest_version + L"（点击该行「立即更新」即可升级）";
                    }
                    status_toast_ = toast_msg;
                    SetSettingsDialogToast(toast_msg);
                    Render();
                }
                delete rep;
            }
            return 0;
        }
        case kMsgShellMenuReady: {
            const uint64_t gen = static_cast<uint64_t>(wp);
            std::vector<ShellExtItem> ext_items;
            if (ctx_menu_.open && ctx_menu_.menu_gen == gen &&
                shell_menu_bridge_.TakeResults(gen, ext_items)) {
                if (ctx_menu_.SetDynamicShellExtItems(gen, std::move(ext_items))) {
                    Render();
                }
            }
            return 0;
        }
        case kMsgTrayIcon:
            if (lp == WM_LBUTTONUP) {
                WakeWindowToFront();
            } else if (lp == WM_LBUTTONDBLCLK) {
                WakeWindowToFront();
                NavigatePane(active_tab_, 0, L"", true);
                Render();
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                ShowTrayContextMenu();
            }
            return 0;
        case WM_COPYDATA: {
            const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
            if (cds && (cds->dwData == 0x424C4B31u || cds->dwData == 0x424C4B32u || cds->dwData == 0x424C4B33u)) {
                std::wstring arg;
                if (cds->lpData && cds->cbData >= sizeof(wchar_t)) {
                    arg.assign(static_cast<const wchar_t*>(cds->lpData));
                }
                {
                    std::lock_guard<std::mutex> lk(data_mutex_);
                    pending_ext_reqs_.push_back({static_cast<uint32_t>(cds->dwData), std::move(arg)});
                }
                PostMessageW(hwnd_, kMsgExternalOpen, 0, 0);
                return TRUE;
            }
            if (cds && cds->dwData == 0x424C4B34u) {
                if (tabs_.size() >= 10) return FALSE;
                std::wstring payload;
                if (cds->lpData && cds->cbData >= sizeof(wchar_t)) {
                    payload.assign(static_cast<const wchar_t*>(cds->lpData));
                }
                TabWorkspace tw;
                tw.panes[0].view_mode = settings_.default_view;
                tw.panes[1].view_mode = settings_.default_view;
                tw.panes[0].group_by = settings_.group_by;
                tw.panes[1].group_by = settings_.group_by;
                tabs_.push_back(std::move(tw));
                active_tab_ = static_cast<int>(tabs_.size()) - 1;
                if (payload.size() >= 2 && payload[0] == L'R' && payload[1] == L'|') {
                    const size_t sep = payload.find(L'|', 2);
                    const int ridx = (sep != std::wstring::npos) ? _wtoi(payload.substr(2, sep - 2).c_str()) : -1;
                    const std::wstring rdir = (sep != std::wstring::npos) ? payload.substr(sep + 1) : L"/";
                    if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
                        BrowseRemoteProfileInPane(active_tab_, 0, ridx, rdir, true);
                    }
                } else if (payload.size() >= 2 && payload[0] == L'L' && payload[1] == L'|') {
                    NavigatePane(active_tab_, 0, payload.substr(2), true);
                } else if (!payload.empty()) {
                    NavigatePane(active_tab_, 0, payload, true);
                }
                WakeWindowToFront();
                SyncPaneWatchers();
                KickAnimation();
                Render();
                return TRUE;
            }
            if (cds && cds->dwData == agent::kCopyDataDumpWorkspaceJson) {
                std::wstring dst_path;
                if (cds->lpData && cds->cbData >= sizeof(wchar_t)) {
                    dst_path.assign(static_cast<const wchar_t*>(cds->lpData));
                }
                return WriteWorkspaceSnapshotJson(dst_path) ? TRUE : FALSE;
            }
            if (cds && cds->dwData == agent::kCopyDataRefreshActivePane) {
                RefreshActivePane();
                Render();
                return TRUE;
            }
            return FALSE;
        }
        case WM_CLOSE:
            HandleCloseRequest();
            return 0;
        case WM_DESTROY:
            shutting_down_.store(true, std::memory_order_relaxed);
            CancelAllFolderSizeJobs();
            if (!opts_.is_inprocess_child || g_primary_window == this) {
                remote::SetRemoteEditSyncCallback(nullptr);
                remote::SetSshHostKeyPromptCallback(nullptr);
                remote::FlushAllDirtyRemoteEditsSync();
            }
            if (global_hotkey_registered_ && hwnd_) {
                UnregisterHotKey(hwnd_, kGlobalSummonHotkeyId);
                global_hotkey_registered_ = false;
            }
            if (quick_search_hotkey_registered_ && hwnd_) {
                UnregisterHotKey(hwnd_, kQuickSearchHotkeyId);
                quick_search_hotkey_registered_ = false;
            }
            quick_search_bar_.Shutdown();
            if (animating_ && hwnd_) {
                KillTimer(hwnd_, kAnimTimerId);
                animating_ = false;
            }
            if (ctx_aim_timer_active_ && hwnd_) {
                KillTimer(hwnd_, kCtxMenuAimTimerId);
                ctx_aim_timer_active_ = false;
            }
            if (tray_retry_timer_active_ && hwnd_) {
                KillTimer(hwnd_, kTrayRetryTimerId);
                tray_retry_timer_active_ = false;
            }
            animated_wallpaper_.Stop();
            host_.ClearVideoLayer();
            shell_select_bridge_.Shutdown();
            shell_menu_bridge_.Shutdown();
            pane_watchers_[0].Stop();
            pane_watchers_[1].Stop();
            if (hwnd_) {
                ui::UnregisterIconNotifyWindow(hwnd_);
                ui::UnregisterThumbnailNotifyWindow(hwnd_);
            }
            RevokeOleDropTarget();
            if (!opts_.is_inprocess_child) {
                if (g_spare_window && g_spare_window != this && g_spare_window->hwnd_) {
                    HWND sp = g_spare_window->hwnd_;
                    g_spare_window = nullptr;
                    DestroyWindow(sp);
                }
                CloseSettingsDialogIfOpen();
                CloseShareManagerDialogIfOpen();
                CloseRemoteManagerDialogIfOpen();
                ClearRemoteClipboardIfOwned();
                RemoveTrayIcon();
                SaveTabSession();
                core::LogLine(L"APP", L"BlinkWindow WM_DESTROY stopping watchdog");
                core::StopUiWatchdog();
                PostQuitMessage(0);
            }
            return 0;
        case WM_NCDESTROY:
            if (opts_.is_inprocess_child) {
                HWND dying = hwnd_;
                hwnd_ = nullptr;
                SetWindowLongPtrW(dying, GWLP_USERDATA, 0);
                delete this;
                return 0;
            }
            return 0;
        default:
            if (msg_taskbar_created_ != 0 && msg == msg_taskbar_created_) {
                if (opts_.is_primary_instance && !opts_.measure_startup) {
                    tray_added_ = false;
                    tray_retry_count_ = 0;
                    EnsureTrayIconWithRetry();
                }
                return 0;
            }
            return DefWindowProcW(hwnd_, msg, wp, lp);
    }
}

LRESULT BlinkWindow::OnNcCalcSize(WPARAM wp, LPARAM lp) {
    if (!wp) return 0;
    auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
    if (IsZoomed(hwnd_)) {
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi)) {
            params->rgrc[0] = mi.rcWork;
        }
    }
    return 0;
}

LRESULT BlinkWindow::OnNcHitTest(POINT screen_pt) {
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    const int border = static_cast<int>(6.0f * host_.Dpi() / 96.0f);
    if (!IsZoomed(hwnd_)) {
        const bool l = screen_pt.x < wr.left + border;
        const bool r = screen_pt.x >= wr.right - border;
        const bool t = screen_pt.y < wr.top + border;
        const bool b = screen_pt.y >= wr.bottom - border;
        if (t && l) return HTTOPLEFT;
        if (t && r) return HTTOPRIGHT;
        if (b && l) return HTBOTTOMLEFT;
        if (b && r) return HTBOTTOMRIGHT;
        if (l) return HTLEFT;
        if (r) return HTRIGHT;
        if (t) return HTTOP;
        if (b) return HTBOTTOM;
    }

    POINT pt = screen_pt;
    ScreenToClient(hwnd_, &pt);
    const float sc = 96.0f / host_.Dpi();
    const float x = pt.x * sc;
    const float y = pt.y * sc;

    if (y < kTitleBarHeight) {
        if (ctx_menu_.ContainsPoint(x, y) || edit_mode_ == EditOverlayMode::CommandPalette) {
            return HTCLIENT;
        }
        for (const auto& h : hits_) {
            if (!h.rect.Contains(x, y)) continue;
            if (h.kind == HitKind::CaptionMin || h.kind == HitKind::CaptionMax ||
                h.kind == HitKind::CaptionClose || h.kind == HitKind::BrandLogo ||
                h.kind == HitKind::TabSelect || h.kind == HitKind::TabClose ||
                h.kind == HitKind::TabAdd) {
                return HTCLIENT;
            }
        }
        return HTCAPTION;
    }
    return HTCLIENT;
}

void BlinkWindow::OnSize(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0) return;
    CommitEditOverlay(false);
    host_.Resize(w, h, static_cast<float>(GetDpiForWindow(hwnd_)));
    animated_wallpaper_.NotifyWindowSize(host_.WidthPx(), host_.HeightPx());
    Render();
}

void BlinkWindow::OnMouseMove(float x, float y) {
    mouse_x_dip_ = x;
    mouse_y_dip_ = y;
    if (!tracking_mouse_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&tme);
        tracking_mouse_ = true;
    }

    // Home card mobile-style drag-reorder with spring slot shifting
    if (home_drag_group_ != 0 && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        home_drag_cur_x_ = x;
        home_drag_cur_y_ = y;
        const float dist = std::hypot(x - home_drag_start_x_, y - home_drag_start_y_);
        if (!home_drag_active_ && dist >= 6.0f) {
            home_drag_active_ = true;
            SetCapture(hwnd_);
            const size_t n = home_slot_rects_[home_drag_group_ - 1].size();
            home_shift_x_.assign(n, ui::SpringFloat{});
            home_shift_y_.assign(n, ui::SpringFloat{});
            for (size_t k = 0; k < n; ++k) {
                home_shift_x_[k].Snap(0.0f);
                home_shift_y_[k].Snap(0.0f);
            }
        }
        if (home_drag_active_) {
            const auto& slots = home_slot_rects_[home_drag_group_ - 1];
            int best_slot = home_drag_target_slot_;
            float best_d2 = 1e30f;
            for (int k = 0; k < static_cast<int>(slots.size()); ++k) {
                const float cx_s = (slots[static_cast<size_t>(k)].left + slots[static_cast<size_t>(k)].right) * 0.5f;
                const float cy_s = (slots[static_cast<size_t>(k)].top + slots[static_cast<size_t>(k)].bottom) * 0.5f;
                const float d2 = (x - cx_s) * (x - cx_s) + (y - cy_s) * (y - cy_s);
                if (d2 < best_d2) { best_d2 = d2; best_slot = k; }
            }
            if (best_slot != home_drag_target_slot_ && best_slot >= 0 && best_slot < static_cast<int>(slots.size())) {
                home_drag_target_slot_ = best_slot;
                const int src = home_drag_src_slot_;
                for (int k = 0; k < static_cast<int>(slots.size()); ++k) {
                    if (k == src) continue;
                    int dst = k;
                    if (src < best_slot && k > src && k <= best_slot) dst = k - 1;
                    else if (src > best_slot && k >= best_slot && k < src) dst = k + 1;
                    home_shift_x_[static_cast<size_t>(k)].target = slots[static_cast<size_t>(dst)].left - slots[static_cast<size_t>(k)].left;
                    home_shift_y_[static_cast<size_t>(k)].target = slots[static_cast<size_t>(dst)].top - slots[static_cast<size_t>(k)].top;
                }
                KickAnimation();
            }
            Render();
            return;
        }
    }

    // Sidebar width drag-resizing
    if (resizing_sidebar_ && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        const float max_side = std::max(180.0f, std::min(460.0f, host_.WidthDip() - 360.0f));
        settings_.sidebar_width = std::clamp(sidebar_drag_start_w_ + (x - sidebar_drag_start_x_), 180.0f, max_side);
        Render();
        return;
    }

    // Column width drag-resizing
    if (resizing_col_ >= 0 && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        const float min_w = (resizing_col_ == 0) ? 140.0f : 64.0f;
        const float max_w = (resizing_col_ == 0) ? 640.0f : 320.0f;
        col_widths_[resizing_col_] = std::clamp(col_drag_start_w_ + (x - col_drag_start_x_), min_w, max_w);
        Render();
        return;
    }

    // Theme drawer vertical scrollbar thumb drag
    if (dragging_drawer_scroll_ && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        const float track_h = std::max(1.0f, drawer_scroll_track_.Height() - drawer_scroll_thumb_.Height());
        const float dy = y - drawer_scroll_drag_start_y_;
        const float ratio = dy / track_h;
        drawer_scroll_y_ = std::clamp(drawer_scroll_drag_start_off_ + ratio * drawer_max_scroll_,
                                      0.0f, drawer_max_scroll_);
        Render();
        return;
    }

    // Smooth draggable slider updates
    if (dragging_slider_ != 0 && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        ApplySliderDrag(dragging_slider_, x, false);
        return;
    }

    // Rubber-band marquee selection
    if (marquee_active_ && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        marquee_cur_x_ = x;
        marquee_cur_y_ = y;
        UpdateMarqueeSelection();
        Render();
        return;
    }

    // Standard Windows OLE drag-out initiation once cursor moves beyond drag threshold
    if (pending_file_drag_ && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        const float dx = x - file_drag_start_x_;
        const float dy = y - file_drag_start_y_;
        if (dx * dx + dy * dy >= 36.0f) {
            pending_file_drag_ = false;
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            const auto& pane = ws.panes[file_drag_pane_];
            if (IsPaneRemote(pane)) {
                auto items = SelectedRemoteItemsOfPane(pane);
                if (!items.empty()) {
                    const auto prof = remotes_[static_cast<size_t>(pane.remote_idx)];
                    std::vector<RemoteDragItem> drag_items;
                    drag_items.reserve(items.size());
                    for (const auto& it : items) {
                        drag_items.push_back({it.name, it.remote_path, it.is_directory, it.size_bytes});
                    }
                    internal_remote_drag_active_ = true;
                    internal_remote_drag_dropped_ = false;
                    internal_remote_drag_src_idx_ = pane.remote_idx;
                    internal_remote_drag_profile_ = prof;
                    internal_remote_drag_items_ = items;
                    drop_hover_active_ = false;

                    const RemoteDragResult drag_res = StartRemoteFileDragDrop(
                        drag_items,
                        [prof](const std::vector<RemoteDragItem>& roots) {
                            return ExpandRemoteDragItems(prof, roots);
                        },
                        [prof](const RemoteDragItem& item, const std::wstring& temp_file) -> bool {
                            return remote::RemoteDownload(prof, item.remote_path, temp_file).ok;
                        });

                    const bool handled_internally = internal_remote_drag_dropped_;
                    internal_remote_drag_active_ = false;
                    internal_remote_drag_dropped_ = false;
                    internal_remote_drag_src_idx_ = -1;
                    internal_remote_drag_items_.clear();
                    drop_hover_active_ = false;

                    if (!handled_internally && drag_res.external_consumed) {
                        if (drag_res.any_external_fetch_failed) {
                            status_toast_ = L"部分远端文件拖出失败，请检查网络连接";
                        } else if (drag_res.effect == DROPEFFECT_MOVE && !items.empty()) {
                            HWND target = hwnd_;
                            pool_.Post(core::TaskLane::HeavyIo, [this, target, prof, moved = std::move(items)]() {
                                size_t ok_cnt = 0;
                                std::wstring last_err;
                                for (const auto& it : moved) {
                                    const auto dr = remote::RemoteDeleteRecursive(prof, it.remote_path, it.is_directory);
                                    if (dr.ok) {
                                        ++ok_cnt;
                                        remote::RemoveSavedRemoteFile(prof, it.remote_path);
                                    } else { last_err = dr.message; break; }
                                }
                                remote::RemoveCachedProfileDirs(prof);
                                std::wstring toast = (ok_cnt == moved.size())
                                    ? (L"已将远端项移动到外部 (" + std::to_wstring(ok_cnt) + L" 项)")
                                    : (last_err.empty() ? L"外部移动后清理远端源文件失败" : last_err);
                                {
                                    std::lock_guard<std::mutex> lock(data_mutex_);
                                    transfer_result_toast_ = std::move(toast);
                                }
                                PostMessageW(target, kMsgTransferDone, 0, 0);
                            });
                        }
                    }
                    Render();
                }
            } else if (pane.IsRecycleBin()) {
                auto rb_items = SelectedRecycleBinItemsOfPane(pane, false);
                if (!rb_items.empty()) {
                    ops::RecycleDragSession drag_session;
                    if (ops::PrepareRecycleBinDragSession(rb_items, drag_session)) {
                        internal_recycle_drag_active_ = true;
                        internal_recycle_drag_dropped_ = false;
                        internal_recycle_drop_is_remote_ = false;
                        internal_recycle_drop_ridx_ = -1;
                        internal_recycle_drop_dest_.clear();
                        internal_recycle_drop_consume_ = true;
                        internal_recycle_drag_items_ = rb_items;
                        drop_hover_active_ = false;

                        const FileDragOutcome out = StartFileDragDropEx(drag_session.staged_paths, true);

                        const bool handled_internally = internal_recycle_drag_dropped_;
                        const bool drop_is_remote = internal_recycle_drop_is_remote_;
                        const int drop_ridx = internal_recycle_drop_ridx_;
                        const std::wstring drop_dest = internal_recycle_drop_dest_;
                        const bool drop_consume = internal_recycle_drop_consume_;
                        internal_recycle_drag_active_ = false;
                        internal_recycle_drag_dropped_ = false;
                        internal_recycle_drop_dest_.clear();
                        internal_recycle_drag_items_.clear();
                        drop_hover_active_ = false;

                        if (handled_internally) {
                            // Synchronously revert staging first so 100% of $R files & directories are back in place
                            ops::FinalizeRecycleBinDragSession(drag_session, ops::RecycleDragDisposition::Cancelled);
                            if (drop_is_remote) {
                                StartRecycleToRemoteTransfer(std::move(rb_items), drop_ridx, drop_dest, drop_consume);
                            } else {
                                StartRecycleToLocalTransfer(std::move(rb_items), drop_dest, drop_consume);
                            }
                        } else {
                            const auto disp = ops::ClassifyRecycleDragDisposition(
                                out.hr, out.drop_effect,
                                out.has_performed_effect, out.performed_effect,
                                out.has_logical_effect, out.logical_effect,
                                drag_session);
                            const auto async_session_dirs = drag_session.session_dirs;
                            ops::FinalizeRecycleBinDragSession(drag_session, disp);

                            if (disp == ops::RecycleDragDisposition::MovedUnoptimized ||
                                disp == ops::RecycleDragDisposition::MovedOptimizedAsync) {
                                status_toast_ = L"已从回收站拖出并还原 " + std::to_wstring(rb_items.size()) + L" 项";
                                RefreshAllLocalAndRecyclePanes();
                                if (disp == ops::RecycleDragDisposition::MovedOptimizedAsync &&
                                    !async_session_dirs.empty()) {
                                    pool_.Post(core::TaskLane::BackgroundUi, [async_session_dirs]() {
                                        for (int attempt = 0; attempt < 20; ++attempt) {
                                            Sleep(150);
                                            bool all_gone = true;
                                            for (const auto& sdir : async_session_dirs) {
                                                WIN32_FIND_DATAW fd{};
                                                HANDLE hf = FindFirstFileW((sdir + L"\\*").c_str(), &fd);
                                                if (hf != INVALID_HANDLE_VALUE) {
                                                    do {
                                                        if (wcscmp(fd.cFileName, L".") == 0 ||
                                                            wcscmp(fd.cFileName, L"..") == 0) continue;
                                                        const std::wstring sub = sdir + L"\\" + fd.cFileName;
                                                        if (!RemoveDirectoryW(sub.c_str())) all_gone = false;
                                                    } while (FindNextFileW(hf, &fd));
                                                    FindClose(hf);
                                                }
                                                SetFileAttributesW(sdir.c_str(), FILE_ATTRIBUTE_NORMAL);
                                                if (!RemoveDirectoryW(sdir.c_str()) &&
                                                    GetFileAttributesW(sdir.c_str()) != INVALID_FILE_ATTRIBUTES) {
                                                    all_gone = false;
                                                }
                                            }
                                            if (all_gone) break;
                                        }
                                    });
                                }
                            } else if (disp == ops::RecycleDragDisposition::Copied) {
                                status_toast_ = L"已从回收站复制 " + std::to_wstring(rb_items.size()) + L" 项到外部应用";
                                Render();
                            } else {
                                Render();
                            }
                        }
                    } else {
                        status_toast_ = L"准备回收站拖出文件失败，请尝试刷新回收站";
                        Render();
                    }
                }
            } else {
                std::vector<std::wstring> paths;
                for (size_t v = 0; v < pane.visible_indices.size() && v < pane.selected.size(); ++v) {
                    if (!pane.selected[v]) continue;
                    const uint32_t eidx = pane.visible_indices[v];
                    if (eidx >= pane.entries.size()) continue;
                    std::wstring full = (eidx < pane.entry_full_paths.size())
                        ? pane.entry_full_paths[eidx]
                        : core::JoinPath(pane.current_path, pane.entries[eidx].name);
                    if (!full.empty()) paths.push_back(std::move(full));
                }
                if (!paths.empty()) {
                    drop_hover_active_ = false;
                    const DWORD eff = StartFileDragDrop(paths);
                    drop_hover_active_ = false;
                    if (eff == DROPEFFECT_MOVE || eff == DROPEFFECT_COPY) {
                        RefreshAllLocalAndRecyclePanes();
                        if (ws.split_mode) {
                            const int other = (ws.active_pane == 0) ? 1 : 0;
                            if (IsPaneRemote(ws.panes[other])) {
                                BrowseRemoteProfileInPane(active_tab_, other, ws.panes[other].remote_idx, ws.panes[other].remote_dir, false);
                            }
                        }
                    } else {
                        Render();
                    }
                }
            }
            return;
        }
    }

    if (ctx_menu_.open) {
        if (ctx_menu_.UpdateHover(x, y)) Render();
        SyncCtxMenuAimTimer();
        return;
    }

    // 1:1 hand-following tab drag-reorder & floating ghost pill tear-off/merge
    if (dragging_tab_ >= 0) {
        if (!(GetKeyState(VK_LBUTTON) & 0x8000)) {
            dragging_tab_ = -1;
            tab_drag_moved_ = false;
            HideTabGhost();
            if (GetCapture() == hwnd_) ReleaseCapture();
            Render();
            return;
        }
        drag_cur_x_ = x;
        drag_cur_y_ = y;
        if (!tab_drag_moved_ && (std::abs(x - drag_start_x_) > 2.0f || std::abs(y - drag_start_y_) > 2.0f)) {
            tab_drag_moved_ = true;
            if (dragging_tab_ != active_tab_ && dragging_tab_ < static_cast<int>(tabs_.size())) {
                active_tab_ = dragging_tab_;
                SyncPaneWatchers();
            }
        }
        const bool outside_bar = (y > kTitleBarHeight + 12.0f || y < -10.0f ||
                                  x < -16.0f || x > host_.WidthDip() + 16.0f);
        if (tab_drag_moved_ && outside_bar) {
            POINT pt{};
            GetCursorPos(&pt);
            const std::wstring title = (dragging_tab_ < static_cast<int>(tabs_.size()))
                ? tabs_[static_cast<size_t>(dragging_tab_)].Active().DisplayTitle()
                : L"Blink";
            struct EnumCtx { HWND self; POINT pt; HWND target; };
            EnumCtx ectx{hwnd_, pt, nullptr};
            EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<EnumCtx*>(lp);
                if (hw == c->self || !IsWindowVisible(hw) || IsIconic(hw)) return TRUE;
                wchar_t cls[64]{};
                if (GetClassNameW(hw, cls, 64) == 0 || wcscmp(cls, L"BlinkV2MainWindowClass") != 0) return TRUE;
                RECT wr{};
                if (!GetWindowRect(hw, &wr)) return TRUE;
                const float dpi_sc = static_cast<float>(GetDpiForWindow(hw)) / 96.0f;
                const int strip_h = static_cast<int>((40.0f + 48.0f) * dpi_sc);
                if (c->pt.x >= wr.left && c->pt.x <= wr.right && c->pt.y >= wr.top - 16 && c->pt.y <= wr.top + strip_h) {
                    c->target = hw;
                    return FALSE;
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ectx));
            const bool was_ghost = tab_ghost_active_;
            ShowOrUpdateTabGhost(pt, title, ectx.target != nullptr);
            if (!was_ghost) Render();
            return;
        }
        if (tab_ghost_active_) {
            HideTabGhost();
        }
        if (tab_drag_moved_) {
            for (const auto& h : hits_) {
                if (h.kind == HitKind::TabSelect && h.param != dragging_tab_ &&
                    h.param >= 0 && h.param < static_cast<int>(tabs_.size()) &&
                    x >= h.rect.left && x <= h.rect.right) {
                    std::swap(tabs_[static_cast<size_t>(dragging_tab_)],
                              tabs_[static_cast<size_t>(h.param)]);
                    dragging_tab_ = h.param;
                    active_tab_ = h.param;
                    break;
                }
            }
            Render();
            return;
        }
    }

    int found = -1;
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        if (hits_[static_cast<size_t>(i)].rect.Contains(x, y)) {
            found = i;
            break;
        }
    }
    const bool live_glass_glow =
        (settings_.theme.backdrop == core::BackdropMode::AeroGlass ||
         settings_.theme.backdrop == core::BackdropMode::HollowGlass) &&
        found >= 0 && found < static_cast<int>(hits_.size()) &&
        (hits_[static_cast<size_t>(found)].kind == HitKind::HomePlaceCard ||
         hits_[static_cast<size_t>(found)].kind == HitKind::HomeDriveCard ||
         hits_[static_cast<size_t>(found)].kind == HitKind::HomeRemoteCard);
    if (found != hovered_hit_ || live_glass_glow) {
        hovered_hit_ = found;
        Render();
    }
}

void BlinkWindow::OnMouseLeave() {
    tracking_mouse_ = false;
    mouse_x_dip_ = -1000.0f;
    mouse_y_dip_ = -1000.0f;
    if (GetCapture() != hwnd_) dragging_tab_ = -1;
    if (hovered_hit_ != -1) {
        hovered_hit_ = -1;
        Render();
    }
}

void BlinkWindow::SyncCtxMenuAimTimer() noexcept {
    if (!hwnd_) return;
    const bool need = ctx_menu_.HasPendingAimSwitch();
    if (need && !ctx_aim_timer_active_) {
        SetTimer(hwnd_, kCtxMenuAimTimerId, 60, nullptr);
        ctx_aim_timer_active_ = true;
    } else if (!need && ctx_aim_timer_active_) {
        KillTimer(hwnd_, kCtxMenuAimTimerId);
        ctx_aim_timer_active_ = false;
    }
}

void BlinkWindow::OnLButtonDown(float x, float y) {
    if (ctx_menu_.open) {
        if (ctx_menu_.ContainsPoint(x, y)) {
            return; // Handled on LButtonUp
        }
        ctx_menu_.Close();
        SyncCtxMenuAimTimer();
        shell_menu_bridge_.CancelActive();
        Render();
    }
    if (edit_mode_ != EditOverlayMode::None) {
        CommitEditOverlay(IsAutoCommitOnBlurMode(edit_mode_));
    }
    SetFocus(hwnd_);

    if (show_theme_drawer_ && !drawer_rect_.Contains(x, y)) {
        bool clicking_toggle = false;
        for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
            if (hits_[static_cast<size_t>(i)].rect.Contains(x, y)) {
                clicking_toggle = (hits_[static_cast<size_t>(i)].kind == HitKind::ThemeDrawerToggle);
                break;
            }
        }
        if (!clicking_toggle) {
            show_theme_drawer_ = false;
            drawer_anim_.target = 0.0f;
            KickAnimation();
            Render();
        }
    }

    if (show_theme_drawer_ && drawer_max_scroll_ > 0.5f && drawer_scroll_track_.Contains(x, y)) {
        if (drawer_scroll_thumb_.Contains(x, y)) {
            dragging_drawer_scroll_ = true;
            drawer_scroll_drag_start_y_ = y;
            drawer_scroll_drag_start_off_ = drawer_scroll_y_;
            SetCapture(hwnd_);
        } else {
            const float thumb_h = drawer_scroll_thumb_.Height();
            const float track_h = std::max(1.0f, drawer_scroll_track_.Height() - thumb_h);
            const float rel = std::clamp((y - drawer_scroll_track_.top - thumb_h * 0.5f) / track_h, 0.0f, 1.0f);
            drawer_scroll_y_ = rel * drawer_max_scroll_;
            Render();
        }
        return;
    }

    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x, y)) continue;
        if (h.kind == HitKind::None) return; // Swallow clicks on overlay drawer background!
        if (h.kind == HitKind::TransferCancelBtn) return; // Prevent PaneActivate marquee from swallowing single-click cancel!
        if (h.kind == HitKind::SortHeader) {
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            ws.active_pane = h.param2;
            ws.panes[h.param2].ToggleSort(static_cast<core::SortField>(h.param));
            PersistPaneViewPrefs(ws.panes[h.param2], core::ViewApplyScope::CurrentOnly);
            if (core::IsFullLogEnabled()) {
                core::LogLine(L"UI", L"SortHeader click field=" + std::to_wstring(h.param) +
                    L" asc=" + (ws.panes[h.param2].sort_asc ? L"1" : L"0"));
            }
            Render();
            return;
        }
        if (h.kind == HitKind::ColHeaderBar) return;
        if (h.kind == HitKind::GroupHeaderToggle || h.kind == HitKind::GroupHeaderSelect) return;
        if (h.kind == HitKind::GroupHeaderToggle || h.kind == HitKind::GroupHeaderSelect) return;
        if (h.kind == HitKind::HomePlaceCard || h.kind == HitKind::HomeDriveCard || h.kind == HitKind::HomeRemoteCard) {
            home_drag_group_ = (h.kind == HitKind::HomePlaceCard) ? 1 : (h.kind == HitKind::HomeDriveCard ? 2 : 3);
            home_drag_src_slot_ = (h.kind == HitKind::HomePlaceCard) ? (h.param - 1) : h.param;
            home_drag_target_slot_ = home_drag_src_slot_;
            home_drag_active_ = false;
            home_drag_start_x_ = home_drag_cur_x_ = x;
            home_drag_start_y_ = home_drag_cur_y_ = y;
            home_drag_grab_dx_ = x - h.rect.left;
            home_drag_grab_dy_ = y - h.rect.top;
            return;
        }
        if (h.kind == HitKind::SidebarResizeGrip) {
            resizing_sidebar_ = true;
            sidebar_drag_start_x_ = x;
            sidebar_drag_start_w_ = std::clamp(settings_.sidebar_width, 180.0f, 460.0f);
            SetCapture(hwnd_);
            Render();
            return;
        }
        if (h.kind == HitKind::SidebarTreeToggle || h.kind == HitKind::SidebarTreeItem) {
            return;
        }
        if (h.kind == HitKind::ColResizeGrip && h.param >= 0 && h.param < 7) {
            resizing_col_ = h.param;
            col_drag_start_x_ = x;
            col_drag_start_w_ = col_widths_[h.param];
            SetCapture(hwnd_);
            return;
        }
        if (h.kind == HitKind::DrawerGlassSlider || h.kind == HitKind::DrawerOpacitySlider ||
            h.kind == HitKind::DrawerWallpaperClaritySlider || h.kind == HitKind::DrawerWallpaperOpacitySlider ||
            h.kind == HitKind::DrawerWallpaperFpsSlider) {
            if (h.kind == HitKind::DrawerGlassSlider) dragging_slider_ = 1;
            else if (h.kind == HitKind::DrawerOpacitySlider) dragging_slider_ = 2;
            else if (h.kind == HitKind::DrawerWallpaperClaritySlider) dragging_slider_ = 3;
            else if (h.kind == HitKind::DrawerWallpaperOpacitySlider) dragging_slider_ = 4;
            else dragging_slider_ = 5;
            SetCapture(hwnd_);
            ApplySliderDrag(dragging_slider_, x, false);
            return;
        }
        if (h.kind == HitKind::TabSelect) {
            dragging_tab_ = h.param;
            drag_start_x_ = x;
            drag_start_y_ = y;
            drag_cur_x_ = x;
            drag_cur_y_ = y;
            drag_grab_offset_x_ = std::clamp(x - h.rect.left, 12.0f, std::max(12.0f, h.rect.Width() - 12.0f));
            tab_drag_moved_ = false;
            SetCapture(hwnd_);
            return;
        }
        if (h.kind == HitKind::FileItem) {
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            const bool switched_pane = (ws.active_pane != h.param2);
            ws.active_pane = h.param2;
            if (switched_pane) SyncShellSelectFolder();
            auto& pane = ws.panes[h.param2];
            if (!pane.located_names_lower.empty()) {
                const auto* clicked_e = pane.EntryAtVisible(h.param);
                if (!clicked_e || pane.located_names_lower.find(clicked_e->name_lower) == pane.located_names_lower.end()) {
                    pane.ClearLocatedHighlight();
                }
            }
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            // Preserve existing multi-selection when pressing on an already-selected item
            // so the user can drag multiple files at once!
            bool already_selected = false;
            if (!ctrl && !shift && h.param >= 0 &&
                h.param < static_cast<int>(pane.selected.size())) {
                if (pane.selected[static_cast<size_t>(h.param)] && pane.SelectedCount() > 1) {
                    already_selected = true;
                }
            }
            if (!already_selected) {
                pane.ClickRow(h.param, ctrl, shift);
            }
            pending_file_drag_ = true;
            file_drag_pane_ = h.param2;
            file_drag_start_x_ = x;
            file_drag_start_y_ = y;
            RefreshPreviewForSelection();
            Render();
            return;
        }
        if (h.kind == HitKind::PaneActivate) {
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            const bool switched_pane = (ws.active_pane != h.param);
            ws.active_pane = h.param;
            if (switched_pane) SyncShellSelectFolder();
            auto& pane = ws.panes[h.param];
            if (!pane.current_path.empty() || pane.is_search_view) {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (ctrl) {
                    marquee_base_sel_ = pane.selected;
                } else {
                    pane.ClearLocatedHighlight();
                    pane.selected.assign(pane.visible_indices.size(), 0);
                    marquee_base_sel_.assign(pane.visible_indices.size(), 0);
                }
                marquee_active_ = true;
                marquee_pane_ = h.param;
                marquee_start_x_ = marquee_cur_x_ = x;
                marquee_start_y_ = marquee_cur_y_ = y;
                SetCapture(hwnd_);
            }
            Render();
            return;
        }
    }
}

void BlinkWindow::OnLButtonUp(float x, float y) {
    pending_file_drag_ = false;
    if (marquee_active_) {
        marquee_active_ = false;
        ReleaseCapture();
        RefreshPreviewForSelection();
        Render();
        return;
    }
    if (home_drag_group_ != 0) {
        const bool was_active = home_drag_active_;
        const int grp = home_drag_group_;
        const int src = home_drag_src_slot_;
        const int dst = home_drag_target_slot_;
        home_drag_group_ = 0;
        home_drag_active_ = false;
        home_shift_x_.clear();
        home_shift_y_.clear();
        if (was_active) {
            ReleaseCapture();
            if (src != dst) CommitHomeCardReorder(grp, src, dst);
            Render();
            return;
        }
    }
    if (resizing_sidebar_) {
        resizing_sidebar_ = false;
        ReleaseCapture();
        core::SaveSettings(settings_);
        Render();
        return;
    }
    if (resizing_col_ >= 0) {
        resizing_col_ = -1;
        ReleaseCapture();
        Render();
        return;
    }
    if (ctx_menu_.open) {
        uint32_t shell_cmd_id = 0;
        const CtxAction act = ctx_menu_.HitTestClick(x, y, &shell_cmd_id);
        if (act != CtxAction::None) {
            ExecuteContextAction(act, shell_cmd_id);
        } else if (!ctx_menu_.ContainsPoint(x, y)) {
            ctx_menu_.Close();
            shell_menu_bridge_.CancelActive();
            Render();
        } else {
            Render();
        }
        return;
    }
    if (dragging_drawer_scroll_) {
        dragging_drawer_scroll_ = false;
        ReleaseCapture();
        Render();
        return;
    }
    if (dragging_slider_ != 0) {
        const int sid = dragging_slider_;
        dragging_slider_ = 0;
        ReleaseCapture();
        ApplySliderDrag(sid, x, true);
        return;
    }

    const int finished_tab = dragging_tab_;
    const bool had_tab_drag = (dragging_tab_ >= 0);
    const bool was_dragging = tab_drag_moved_;
    const bool was_ghost = tab_ghost_active_;
    dragging_tab_ = -1;
    tab_drag_moved_ = false;
    HideTabGhost();
    if (had_tab_drag && GetCapture() == hwnd_) ReleaseCapture();
    if (was_ghost && finished_tab >= 0 && finished_tab < static_cast<int>(tabs_.size())) {
        POINT pt{};
        GetCursorPos(&pt);
        struct EnumCtx { HWND self; POINT pt; HWND target; };
        EnumCtx ectx{hwnd_, pt, nullptr};
        EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (hw == c->self || !IsWindowVisible(hw) || IsIconic(hw)) return TRUE;
            wchar_t cls[64]{};
            if (GetClassNameW(hw, cls, 64) == 0 || wcscmp(cls, L"BlinkV2MainWindowClass") != 0) return TRUE;
            RECT wr{};
            if (!GetWindowRect(hw, &wr)) return TRUE;
            const float dpi_sc = static_cast<float>(GetDpiForWindow(hw)) / 96.0f;
            const int strip_h = static_cast<int>((40.0f + 48.0f) * dpi_sc);
            if (c->pt.x >= wr.left && c->pt.x <= wr.right && c->pt.y >= wr.top - 16 && c->pt.y <= wr.top + strip_h) {
                c->target = hw;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ectx));
        if (ectx.target) {
            const auto& p = tabs_[static_cast<size_t>(finished_tab)].Active();
            std::wstring payload = IsPaneRemote(p)
                ? (L"R|" + std::to_wstring(p.remote_idx) + L"|" + p.remote_dir)
                : (L"L|" + p.current_path);
            COPYDATASTRUCT cds{};
            cds.dwData = 0x424C4B34u;
            cds.cbData = static_cast<DWORD>((payload.size() + 1) * sizeof(wchar_t));
            cds.lpData = const_cast<wchar_t*>(payload.c_str());
            DWORD_PTR res = 0;
            if (SendMessageTimeoutW(ectx.target, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                    SMTO_ABORTIFHUNG, 1500, &res) && res == TRUE) {
                ForceWindowToForeground(ectx.target);
                if (tabs_.size() > 1) {
                    CloseTabAt(finished_tab, false);
                } else if (opts_.is_primary_instance) {
                    ShowWindow(hwnd_, SW_HIDE);
                } else {
                    PostMessageW(hwnd_, WM_CLOSE, 0, 0);
                }
                return;
            }
        }
        if (tabs_.size() > 1) {
            DetachTabToNewWindow(finished_tab, pt, false);
        } else {
            SetWindowPos(hwnd_, nullptr, pt.x - 160, pt.y - 20, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
            ForceWindowToForeground(hwnd_);
            Render();
        }
        return;
    }
    if (was_dragging) {
        Render();
        return;
    }

    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x, y)) continue;

        auto& ws = tabs_[static_cast<size_t>(active_tab_)];
        const int active_p = ws.split_mode ? ws.active_pane : 0;

        switch (h.kind) {
            case HitKind::None: return; // Swallow clicks on overlay drawer background!
            case HitKind::CaptionMin: ShowWindow(hwnd_, SW_MINIMIZE); return;
            case HitKind::CaptionMax: ShowWindow(hwnd_, IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE); return;
            case HitKind::CaptionClose: PostMessageW(hwnd_, WM_CLOSE, 0, 0); return;
            case HitKind::TabSelect:
                active_tab_ = h.param;
                SyncPaneWatchers();
                KickAnimation();
                Render();
                return;
            case HitKind::TabClose:
                CloseTabAt(h.param, true);
                return;
            case HitKind::TabAdd:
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
                return;
            case HitKind::NavBack: GoBack(); return;
            case HitKind::NavForward: GoForward(); return;
            case HitKind::NavUp: GoUp(); return;
            case HitKind::NavRefresh: RefreshActivePane(); return;
            case HitKind::CrumbClick:
                if (h.param >= 0 && h.param < static_cast<int>(active_crumbs_.size())) {
                    const std::wstring& target = active_crumbs_[static_cast<size_t>(h.param)].full_path;
                    if (IsPaneRemote(ws.panes[active_p]) && h.param > 0) {
                        BrowseRemoteProfileInPane(active_tab_, active_p, ws.panes[active_p].remote_idx, target);
                    } else {
                        NavigatePane(active_tab_, active_p, target);
                    }
                }
                return;
            case HitKind::AddressEdit:
                BeginEditOverlay(EditOverlayMode::AddressBar);
                return;
            case HitKind::FilterEdit:
                BeginEditOverlay(EditOverlayMode::FilterBox);
                return;
            case HitKind::FilterClear:
                if (global_search_mode_) RunGlobalSearch(L"");
                else { ws.Active().SetFilter(L""); Render(); }
                return;
            case HitKind::GlobalSearchToggle:
                global_search_mode_ = !global_search_mode_;
                if (!global_search_mode_ && ws.Active().is_search_view) {
                    if (IsPaneRemote(ws.Active())) {
                        BrowseRemoteProfileInPane(active_tab_, active_p, ws.Active().remote_idx, ws.Active().remote_dir, false);
                    } else {
                        NavigatePane(active_tab_, active_p, ws.Active().current_path, false);
                    }
                } else {
                    Render();
                }
                return;
            case HitKind::IndexRebuildClick:
                RebuildIndexAsync();
                return;
            case HitKind::GroupHeaderSelect: {
                if (h.param2 >= 0 && h.param2 <= 1) {
                    ws.active_pane = h.param2;
                    auto& tpane = ws.panes[h.param2];
                    tpane.ClearLocatedHighlight();
                    const bool add_mode = (GetKeyState(VK_CONTROL) & 0x8000) != 0 || tpane.IsGroupFullySelected(h.param);
                    tpane.SelectGroup(h.param, add_mode);
                    RefreshPreviewForSelection();
                    Render();
                }
                return;
            }
            case HitKind::GroupHeaderToggle: {
                if (h.param2 >= 0 && h.param2 <= 1) {
                    ws.active_pane = h.param2;
                    auto& tpane = ws.panes[h.param2];
                    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                        tpane.ClearLocatedHighlight();
                        tpane.SelectGroup(h.param, true);
                        RefreshPreviewForSelection();
                    } else if (h.param >= 0 && h.param < static_cast<int>(tpane.groups.size())) {
                        const std::wstring gkey = tpane.groups[static_cast<size_t>(h.param)].key;
                        tpane.ToggleGroupCollapsed(gkey);
                    }
                    Render();
                }
                return;
            }
            case HitKind::ViewModeToggle: {
                const auto& ap = ws.Active();
                const bool has_ov = core::HasCustomFolderViewOverride(settings_, ScopeKeyForPane(ap));
                ctx_menu_.OpenForViewDropdown(
                    h.rect.left, h.rect.bottom + 4.0f, host_.WidthDip(), host_.HeightDip(),
                    static_cast<int>(ap.view_mode), settings_.show_hidden,
                    static_cast<int>(ap.group_by), settings_.show_folder_sizes,
                    ap.AnyGroupCollapsed(),
                    static_cast<int>(ap.sort_field), ap.sort_asc, ap.IsRecycleBin(), has_ov);
                ctx_anim_.Snap(0.0f);
                ctx_anim_.target = 1.0f;
                KickAnimation();
                Render();
                return;
            }
            case HitKind::SortModeToggle: {
                const auto& ap = ws.Active();
                const bool has_ov = core::HasCustomFolderViewOverride(settings_, ScopeKeyForPane(ap));
                ctx_menu_.OpenForSortDropdown(
                    h.rect.left, h.rect.bottom + 4.0f, host_.WidthDip(), host_.HeightDip(),
                    static_cast<int>(ap.sort_field), ap.sort_asc, ap.IsRecycleBin(), has_ov);
                ctx_anim_.Snap(0.0f);
                ctx_anim_.target = 1.0f;
                KickAnimation();
                Render();
                return;
            }
            case HitKind::BrandLogo: {
                ctx_menu_.OpenForAppPrefs(
                    h.rect.left, h.rect.bottom + 4.0f, host_.WidthDip(), host_.HeightDip(),
                    settings_.close_action, is_default_fm_);
                ctx_anim_.Snap(0.0f);
                ctx_anim_.target = 1.0f;
                KickAnimation();
                Render();
                return;
            }
            case HitKind::SplitToggle:
                SetSplitPaneEnabled(!ws.split_mode);
                return;
            case HitKind::CompareToggle:
                compare_mode_ = !compare_mode_;
                status_toast_ = compare_mode_ ? L"已开启双栏目录差异对比（独有 / 较新 / 较旧）" : L"已关闭双栏目录对比";
                Render();
                return;
            case HitKind::CommandPaletteItem:
                ExecuteCommandPaletteIndex(h.param);
                return;
            case HitKind::PreviewToggle:
                show_preview_pane_ = !show_preview_pane_;
                preview_anim_.target = show_preview_pane_ ? 1.0f : 0.0f;
                RefreshPreviewForSelection();
                KickAnimation();
                Render();
                return;
            case HitKind::PreviewOpenBtn:
                if (ws.Active().focused_row >= 0) ActivateVisibleItem(active_p, ws.Active().focused_row);
                return;
            case HitKind::PreviewRenameBtn:
                BeginRenameSelected();
                return;
            case HitKind::PreviewExtractBtn:
                ExtractSelectedArchive();
                return;
            case HitKind::PreviewPropsBtn:
                OpenPropertiesForActiveSelection();
                return;
            case HitKind::HiddenToggle:
                settings_.show_hidden = !settings_.show_hidden;
                core::SaveSettings(settings_);
                sidebar_tree_.InvalidateAllLoadedChildren();
                RefreshAllExpandedSidebarNodes();
                RefreshActivePane();
                return;
            case HitKind::ThemeDrawerToggle:
                show_theme_drawer_ = !show_theme_drawer_;
                drawer_anim_.target = show_theme_drawer_ ? 1.0f : 0.0f;
                KickAnimation();
                Render();
                return;
            case HitKind::SidebarPlace:
            case HitKind::HomePlaceCard: {
                std::wstring target;
                {
                    std::lock_guard<std::mutex> lock(data_mutex_);
                    if (h.param >= 0 && h.param < static_cast<int>(places_.size())) {
                        target = places_[static_cast<size_t>(h.param)].path;
                    }
                }
                const int target_pane = (h.kind == HitKind::HomePlaceCard) ? h.param2 : active_p;
                ws.active_pane = target_pane;
                NavigatePane(active_tab_, target_pane, target);
                return;
            }
            case HitKind::SidebarDrive:
            case HitKind::HomeDriveCard: {
                std::wstring target;
                {
                    std::lock_guard<std::mutex> lock(data_mutex_);
                    if (h.param >= 0 && h.param < static_cast<int>(drives_.size())) {
                        target = drives_[static_cast<size_t>(h.param)].root;
                    }
                }
                if (!target.empty()) {
                    const int target_pane = (h.kind == HitKind::HomeDriveCard) ? h.param2 : active_p;
                    ws.active_pane = target_pane;
                    NavigatePane(active_tab_, target_pane, target);
                }
                return;
            }
            case HitKind::SidebarRemoteAdd:
                AddRemoteConnection();
                return;
            case HitKind::SidebarTreeToggle:
                if (h.param >= 0 && h.param < static_cast<int>(sidebar_toggle_targets_.size())) {
                    const auto tgt = sidebar_toggle_targets_[static_cast<size_t>(h.param)];
                    ToggleSidebarTreeTarget(tgt, false);
                }
                return;
            case HitKind::SidebarTreeItem:
                if (h.param >= 0 && h.param < static_cast<int>(sidebar_tree_rows_.size())) {
                    const auto row = sidebar_tree_rows_[static_cast<size_t>(h.param)];
                    ws.active_pane = active_p;
                    if (row.remote_idx >= 0 && row.remote_idx < static_cast<int>(remotes_.size())) {
                        BrowseRemoteProfileInPane(active_tab_, active_p, row.remote_idx, row.full_path, true);
                    } else if (row.remote_idx < 0) {
                        NavigatePane(active_tab_, active_p, row.full_path, true);
                    }
                }
                return;
            case HitKind::SidebarPinAdd:
                PinActiveLocationToFavorites();
                return;
            case HitKind::SidebarPinnedItem:
                OpenPinnedFavorite(h.param, active_tab_, active_p);
                return;
            case HitKind::SidebarPinnedRemove:
                if (h.param >= 0 && h.param < static_cast<int>(settings_.pinned_folders.size())) {
                    settings_.pinned_folders.erase(settings_.pinned_folders.begin() + h.param);
                    core::SaveSettings(settings_);
                    status_toast_ = L"已从侧边栏取消固定";
                    Render();
                }
                return;
            case HitKind::HomeRemoteCard:
            case HitKind::SidebarRemoteItem:
                if (h.param >= 0 && h.param < static_cast<int>(remotes_.size())) {
                    BrowseRemoteProfile(h.param, remotes_[static_cast<size_t>(h.param)].remote_root);
                }
                return;
            case HitKind::SidebarRemoteRemove:
                if (h.param >= 0 && h.param < static_cast<int>(remotes_.size())) {
                    const auto prof = remotes_[static_cast<size_t>(h.param)];
                    remote::DeleteRemoteCredential(L"BlinkV2:Remote:" + prof.endpoint + L"|" + prof.username);
                    remotes_.erase(remotes_.begin() + h.param);
                    ClearRemoteProfileReferences(h.param);
                    remote::SaveRemoteProfiles(remotes_);
                    status_toast_ = L"已删除远端连接：" + prof.name;
                    Render();
                }
                return;
            case HitKind::SortHeader:
            case HitKind::ColHeaderBar:
                return; // Already handled immediately on LButtonDown / LButtonDblClk
            case HitKind::DrawerBackdrop:
                settings_.theme.backdrop = static_cast<core::BackdropMode>(h.param);
                RefreshTheme(true);
                Render();
                return;
            case HitKind::DrawerColorMode:
                settings_.theme.color_mode = static_cast<core::ColorMode>(h.param);
                RefreshTheme(true);
                Render();
                return;
            case HitKind::DrawerAccent:
                if (h.param >= 0 && h.param < static_cast<int>(std::size(kAccentSwatches))) {
                    settings_.theme.accent = kAccentSwatches[h.param];
                    RefreshTheme(true);
                    Render();
                }
                return;
            case HitKind::DrawerAnim:
                settings_.theme.animation = static_cast<core::AnimationPreset>(h.param);
                core::SaveSettings(settings_);
                KickAnimation();
                Render();
                return;
            case HitKind::DrawerWallpaperPick:
                PickWallpaperFile();
                return;
            case HitKind::DrawerWallpaperClear:
                settings_.theme.background_image_path.clear();
                show_video_settings_ = false;
                ReloadWallpaperBitmap();
                core::SaveSettings(settings_);
                Render();
                return;
            case HitKind::DrawerVideoSettingsToggle:
                show_video_settings_ = !show_video_settings_;
                Render();
                return;
            case HitKind::DrawerVideoAudioToggle:
                settings_.wallpaper_video_audio = !settings_.wallpaper_video_audio;
                animated_wallpaper_.UpdateConfig({
                    (!opts_.is_inprocess_child) && settings_.wallpaper_video_audio,
                    settings_.wallpaper_pause_mode,
                    settings_.wallpaper_fps
                });
                core::SaveSettings(settings_);
                Render();
                return;
            case HitKind::DrawerVideoPauseMode:
                settings_.wallpaper_pause_mode = static_cast<core::WallpaperPauseMode>(std::clamp(h.param, 0, 3));
                animated_wallpaper_.UpdateConfig({
                    (!opts_.is_inprocess_child) && settings_.wallpaper_video_audio,
                    settings_.wallpaper_pause_mode,
                    settings_.wallpaper_fps
                });
                core::SaveSettings(settings_);
                Render();
                return;
            case HitKind::DrawerFolderPreviewToggle:
                settings_.theme.folder_content_preview = !settings_.theme.folder_content_preview;
                ui::SetGlobalIconStyle({settings_.theme.global_folder_icon, settings_.theme.global_folder_front_icon,
                                        settings_.theme.global_file_icon, settings_.theme.folder_content_preview,
                                        settings_.theme.global_icon_override_custom});
                core::SaveSettings(settings_);
                Render();
                return;
            case HitKind::DrawerGlobalIconOverrideToggle:
                settings_.theme.global_icon_override_custom = !settings_.theme.global_icon_override_custom;
                ui::SetGlobalIconStyle({settings_.theme.global_folder_icon, settings_.theme.global_folder_front_icon,
                                        settings_.theme.global_file_icon, settings_.theme.folder_content_preview,
                                        settings_.theme.global_icon_override_custom});
                core::SaveSettings(settings_);
                Render();
                return;
            case HitKind::DrawerGlobalFolderIconPick:
            case HitKind::DrawerGlobalFolderFrontPick:
            case HitKind::DrawerGlobalFileIconPick: {
                wchar_t fbuf[MAX_PATH]{};
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd_;
                ofn.lpstrFilter = L"图标与图片 (*.ico;*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.exe;*.dll)\0*.ico;*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.exe;*.dll\0所有文件 (*.*)\0*.*\0";
                ofn.lpstrFile = fbuf;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn) && fbuf[0] != L'\0') {
                    if (h.kind == HitKind::DrawerGlobalFolderIconPick) settings_.theme.global_folder_icon = fbuf;
                    else if (h.kind == HitKind::DrawerGlobalFolderFrontPick) settings_.theme.global_folder_front_icon = fbuf;
                    else settings_.theme.global_file_icon = fbuf;
                    ui::SetGlobalIconStyle({settings_.theme.global_folder_icon, settings_.theme.global_folder_front_icon,
                                            settings_.theme.global_file_icon, settings_.theme.folder_content_preview,
                                            settings_.theme.global_icon_override_custom});
                    core::SaveSettings(settings_);
                    Render();
                }
                return;
            }
            case HitKind::DrawerGlobalFolderIconClear:
            case HitKind::DrawerGlobalFolderFrontClear:
            case HitKind::DrawerGlobalFileIconClear:
                if (h.kind == HitKind::DrawerGlobalFolderIconClear) settings_.theme.global_folder_icon.clear();
                else if (h.kind == HitKind::DrawerGlobalFolderFrontClear) settings_.theme.global_folder_front_icon.clear();
                else settings_.theme.global_file_icon.clear();
                ui::SetGlobalIconStyle({settings_.theme.global_folder_icon, settings_.theme.global_folder_front_icon,
                                        settings_.theme.global_file_icon, settings_.theme.folder_content_preview,
                                        settings_.theme.global_icon_override_custom});
                core::SaveSettings(settings_);
                Render();
                return;
            case HitKind::DrawerLocateBadgePick: {
                wchar_t fbuf[MAX_PATH]{};
                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd_;
                ofn.lpstrFilter = L"提示贴图与图标 (*.png;*.webp;*.gif;*.ico;*.jpg;*.jpeg;*.bmp)\0*.png;*.webp;*.gif;*.ico;*.jpg;*.jpeg;*.bmp\0所有文件 (*.*)\0*.*\0";
                ofn.lpstrFile = fbuf;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn) && fbuf[0] != L'\0') {
                    settings_.theme.locate_badge_image = fbuf;
                    ReloadLocateBadgeBitmap();
                    core::SaveSettings(settings_);
                    status_toast_ = L"已设置定位目标右上角自定义提示图片";
                    Render();
                }
                return;
            }
            case HitKind::DrawerLocateBadgeClear:
                settings_.theme.locate_badge_image.clear();
                ReloadLocateBadgeBitmap();
                core::SaveSettings(settings_);
                status_toast_ = L"已恢复默认发光定位提示角标";
                Render();
                return;
            case HitKind::DrawerFolderColor:
                if (h.param >= 0 && h.param < static_cast<int>(std::size(kFolderColorKeys))) {
                    ApplyCustomFolderColor(kFolderColorKeys[h.param]);
                }
                return;
            case HitKind::DrawerDefaultFmToggle: {
                std::wstring msg;
                SetBlinkDefaultFileManager(!is_default_fm_, true, &msg);
                is_default_fm_ = IsBlinkDefaultFileManager();
                status_toast_ = msg;
                Render();
                return;
            }
            case HitKind::TransferCancelBtn:
                if (transfer_active_) {
                    transfer_cancel_.store(true);
                    transfer_label_ = L"正在取消传输…";
                    status_toast_ = L"正在取消传输…";
                    Render();
                }
                return;
            case HitKind::SidebarShareManager:
                OpenShareManager();
                return;
            case HitKind::SidebarLanScan:
                ScanLanPeersAsync();
                return;
            case HitKind::SidebarLanPeer:
                ConnectToLanPeer(h.param);
                return;
            default:
                break;
        }
    }
}

void BlinkWindow::OnLButtonDblClk(float x, float y) {
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x, y)) continue;
        if (h.kind == HitKind::None) return; // Never leak dblclk through drawer!
        if (h.kind == HitKind::SortHeader) {
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            ws.active_pane = h.param2;
            ws.panes[h.param2].ToggleSort(static_cast<core::SortField>(h.param));
            PersistPaneViewPrefs(ws.panes[h.param2], core::ViewApplyScope::CurrentOnly);
            Render();
            return;
        }
        if (h.kind == HitKind::ColHeaderBar) return;
        if (h.kind == HitKind::SidebarResizeGrip) {
            settings_.sidebar_width = 224.0f;
            core::SaveSettings(settings_);
            Render();
            return;
        }
        if (h.kind == HitKind::SidebarTreeToggle) {
            return;
        }
        if (h.kind == HitKind::SidebarTreeItem) {
            if (h.param >= 0 && h.param < static_cast<int>(sidebar_tree_rows_.size())) {
                const auto row = sidebar_tree_rows_[static_cast<size_t>(h.param)];
                ToggleSidebarTreeTarget({row.scope_id, row.node_key, row.full_path, row.remote_idx}, false);
            }
            return;
        }
        if (h.kind == HitKind::SidebarDrive) {
            std::wstring root;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (h.param >= 0 && h.param < static_cast<int>(drives_.size())) {
                    root = drives_[static_cast<size_t>(h.param)].root;
                }
            }
            if (!root.empty()) {
                const std::wstring scope = L"D:" + core::ToLowerFast(root);
                ToggleSidebarTreeTarget({scope, core::SidebarTreeState::MakeNodeKey(scope, root, false), root, -1}, false);
            }
            return;
        }
        if (h.kind == HitKind::SidebarTreeItem &&
            h.param >= 0 && h.param < static_cast<int>(sidebar_tree_rows_.size())) {
            const auto row = sidebar_tree_rows_[static_cast<size_t>(h.param)];
            TabWorkspace nw;
            nw.panes[0].view_mode = settings_.default_view;
            nw.panes[1].view_mode = settings_.default_view;
            nw.panes[0].group_by = settings_.group_by;
            nw.panes[1].group_by = settings_.group_by;
            tabs_.push_back(std::move(nw));
            active_tab_ = static_cast<int>(tabs_.size()) - 1;
            if (row.remote_idx >= 0 && row.remote_idx < static_cast<int>(remotes_.size())) {
                BrowseRemoteProfileInPane(active_tab_, 0, row.remote_idx, row.full_path, true);
            } else {
                NavigatePane(active_tab_, 0, row.full_path, true);
            }
            SyncPaneWatchers();
            KickAnimation();
            Render();
            return;
        }
        if (h.kind == HitKind::SidebarPinnedItem) {
            if (h.param >= 0 && h.param < static_cast<int>(settings_.pinned_folders.size())) {
                const std::wstring pf = settings_.pinned_folders[static_cast<size_t>(h.param)];
                std::wstring rname, rdir;
                if (DecodeRemotePin(pf, rname, rdir)) {
                    int ridx = -1;
                    for (int k = 0; k < static_cast<int>(remotes_.size()); ++k) {
                        if (_wcsicmp(remotes_[static_cast<size_t>(k)].name.c_str(), rname.c_str()) == 0) {
                            ridx = k;
                            break;
                        }
                    }
                    if (ridx >= 0) {
                        const std::wstring scope = L"PR:" + core::ToLowerFast(pf);
                        ToggleSidebarTreeTarget({scope, core::SidebarTreeState::MakeNodeKey(scope, rdir, true), rdir, ridx}, false);
                    }
                } else if (!pf.empty()) {
                    const std::wstring scope = L"P:" + core::ToLowerFast(pf);
                    ToggleSidebarTreeTarget({scope, core::SidebarTreeState::MakeNodeKey(scope, pf, false), pf, -1}, false);
                }
            }
            return;
        }
        if (h.kind == HitKind::SidebarPlace) {
            std::wstring target;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (h.param >= 0 && h.param < static_cast<int>(places_.size())) {
                    target = places_[static_cast<size_t>(h.param)].path;
                }
            }
            if (!target.empty() && !core::IsRecycleBinPath(target)) {
                const std::wstring scope = L"Q:" + core::ToLowerFast(target);
                ToggleSidebarTreeTarget({scope, core::SidebarTreeState::MakeNodeKey(scope, target, false), target, -1}, false);
            }
            return;
        }
        if (h.kind == HitKind::SidebarRemoteItem) {
            if (h.param >= 0 && h.param < static_cast<int>(remotes_.size())) {
                const auto& rprof = remotes_[static_cast<size_t>(h.param)];
                const std::wstring rroot = rprof.remote_root.empty() ? L"/" : remote::NormalizeRemotePath(rprof.remote_root);
                const std::wstring scope = L"R:" + core::ToLowerFast(rprof.name);
                ToggleSidebarTreeTarget({scope, core::SidebarTreeState::MakeNodeKey(scope, rroot, true), rroot, h.param}, false);
            }
            return;
        }
        if (h.kind == HitKind::FileItem) {
            const bool force_admin = ((GetKeyState(VK_CONTROL) & 0x8000) != 0) &&
                                     ((GetKeyState(VK_SHIFT) & 0x8000) != 0);
            ActivateVisibleItem(h.param2, h.param, force_admin);
            return;
        }
    }
}

void BlinkWindow::OnRButtonUp(float x, float y) {
    if (edit_mode_ != EditOverlayMode::None) {
        CommitEditOverlay(IsAutoCommitOnBlurMode(edit_mode_));
    }
    const float W = host_.WidthDip();
    const float H = host_.HeightDip();

    // Never leak right-clicks through the Appearance drawer!
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x, y)) continue;
        if (h.kind == HitKind::None ||
            (h.kind >= HitKind::DrawerBackdrop && h.kind <= HitKind::DrawerFolderColor)) {
            return;
        }
        break;
    }

    // 00. Right-clicked on a tab -> open Win11 Explorer tab context menu
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (h.rect.Contains(x, y) && (h.kind == HitKind::TabSelect || h.kind == HitKind::TabClose) &&
            h.param >= 0 && h.param < static_cast<int>(tabs_.size())) {
            ctx_tab_idx_ = h.param;
            ctx_menu_.OpenForTab(h.param, x, y, W, H, static_cast<int>(tabs_.size()), !closed_tabs_.empty());
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
    }

    // 0. Right-clicked on a sidebar remote connection -> open unified Fluent context menu
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (h.rect.Contains(x, y) &&
            (h.kind == HitKind::SidebarRemoteItem || h.kind == HitKind::SidebarRemoteRemove || h.kind == HitKind::HomeRemoteCard) &&
            h.param >= 0 && h.param < static_cast<int>(remotes_.size())) {
            const auto& rprof = remotes_[static_cast<size_t>(h.param)];
            const bool can_mount = (rprof.protocol == remote::RemoteProtocol::WebDav ||
                                    rprof.protocol == remote::RemoteProtocol::Sftp);
            const std::wstring mdrv = can_mount ? remote::GetMountedRemoteDriveLetter(rprof.name) : L"";
            ctx_menu_.OpenForRemote(h.param, x, y, W, H, can_mount, mdrv);
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
    }

    // 0a2. Right-clicked on Details column header bar (including trailing blank) -> toggle columns
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (h.rect.Contains(x, y) &&
            (h.kind == HitKind::ColHeaderBar || h.kind == HitKind::SortHeader || h.kind == HitKind::ColResizeGrip)) {
            const int target_p = (h.kind == HitKind::ColHeaderBar) ? h.param : h.param2;
            ctx_menu_.OpenForColumnHeader(target_p, x, y, W, H, settings_.detail_columns_mask);
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
    }

    // 0b. Right-clicked on top-left Blink Brand Logo -> open Preferences menu
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (h.rect.Contains(x, y) && h.kind == HitKind::BrandLogo) {
            ctx_menu_.OpenForAppPrefs(x, y, W, H, settings_.close_action, is_default_fm_);
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
    }

    // 0c. Right-clicked on a sidebar drive or Home drive card -> open drive menu with Share & Properties
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (h.rect.Contains(x, y) &&
            (h.kind == HitKind::SidebarDrive || h.kind == HitKind::HomeDriveCard) &&
            h.param >= 0) {
            bool can_format = true;
            bool can_eject = false;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (h.param >= 0 && h.param < static_cast<int>(drives_.size())) {
                    const std::wstring root = drives_[static_cast<size_t>(h.param)].root;
                    wchar_t win_dir[MAX_PATH]{};
                    GetWindowsDirectoryW(win_dir, MAX_PATH);
                    const wchar_t sys_drv = (win_dir[0] != L'\0') ? static_cast<wchar_t>(towupper(win_dir[0])) : L'C';
                    if (!root.empty() && static_cast<wchar_t>(towupper(root[0])) == sys_drv) {
                        can_format = false;
                    }
                    const UINT dt = GetDriveTypeW(root.c_str());
                    can_eject = (dt == DRIVE_REMOVABLE || dt == DRIVE_CDROM);
                }
            }
            ctx_menu_.OpenForDrive(h.param, x, y, W, H, can_format, can_eject);
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
    }

    // 0d. Right-clicked on a sidebar tree node, quick place, pinned favorite, or sidebar blank area
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x, y)) continue;
        if (h.kind == HitKind::SidebarTreeItem &&
            h.param >= 0 && h.param < static_cast<int>(sidebar_tree_rows_.size())) {
            ctx_tree_item_ = sidebar_tree_rows_[static_cast<size_t>(h.param)];
            ctx_menu_.OpenForSidebarTreeNode(h.param, ctx_tree_item_.expanded, ctx_tree_item_.known_empty,
                                             ctx_tree_item_.remote_idx >= 0, x, y, W, H);
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
        if (h.kind == HitKind::SidebarPlace && h.param >= 0) {
            const bool is_home = (h.param == 0);
            bool is_rb_place = false;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (h.param < static_cast<int>(places_.size())) {
                    is_rb_place = core::IsRecycleBinPath(places_[static_cast<size_t>(h.param)].path);
                }
            }
            ctx_menu_.OpenForSidebar(h.param, false, is_home, x, y, W, H, BuildSidebarPlaceToggles(), is_rb_place);
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
        if ((h.kind == HitKind::SidebarPinnedItem || h.kind == HitKind::SidebarPinnedRemove) && h.param >= 0) {
            ctx_menu_.OpenForSidebar(h.param, true, false, x, y, W, H, BuildSidebarPlaceToggles());
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
    }
    if (sidebar_rect_.Contains(x, y)) {
        ctx_menu_.OpenForSidebar(-1, false, true, x, y, W, H, BuildSidebarPlaceToggles());
        ctx_anim_.Snap(0.0f);
        ctx_anim_.target = 1.0f;
        KickAnimation();
        Render();
        return;
    }

    // 1. Right-clicked on a specific file or folder
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (h.rect.Contains(x, y) && h.kind == HitKind::FileItem) {
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            ws.active_pane = h.param2;
            auto& pane = ws.panes[h.param2];
            if (h.param >= 0 && h.param < static_cast<int>(pane.selected.size())) {
                if (pane.selected[static_cast<size_t>(h.param)] == 0) {
                    pane.ClickRow(h.param, false, false);
                    RefreshPreviewForSelection();
                } else if (pane.focused_row != h.param) {
                    pane.focused_row = h.param;
                    RefreshPreviewForSelection();
                }
            }
            bool clip_hdrop = false, clip_img = false, clip_txt = false;
            remote::QueryWindowsClipboardDirectPasteFormats(clip_hdrop, clip_img, clip_txt);
            const bool has_fclip = clip_hdrop ||
                                   (remote_clipboard_.active && !remote_clipboard_.items.empty()) ||
                                   (recycle_clipboard_.active && !recycle_clipboard_.items.empty());
            const auto* e = pane.EntryAtVisible(h.param);
            const bool is_dir = e ? e->is_directory : false;
            if (IsPaneRemote(pane)) {
                ctx_menu_.OpenForRemoteItem(h.param2, x, y, W, H, is_dir, clip_img, clip_txt, has_fclip,
                                            std::max<size_t>(1, pane.SelectedCount()));
            } else if (pane.IsRecycleBin()) {
                ctx_menu_.OpenForRecycleBinItem(h.param2, x, y, W, H);
            } else {
                const bool is_arch = e ? (!e->is_directory && ops::IsSupportedArchiveExt(e->extension)) : false;
                const bool ext_verbs = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                auto static_ext = GetCachedStaticShellVerbs(
                    is_dir ? StaticVerbScope::Directory : StaticVerbScope::File, ext_verbs);
                auto paths = SelectedPathsOfActivePane();
                bool on_mounted_remote = false;
                if (!paths.empty() && paths[0].size() >= 2 && paths[0][1] == L':') {
                    const wchar_t dl = static_cast<wchar_t>(towupper(paths[0][0]));
                    for (const auto& md : remote::ListMountedRemoteDrives()) {
                        if (!md.drive_letter.empty() && static_cast<wchar_t>(towupper(md.drive_letter[0])) == dl) {
                            on_mounted_remote = true;
                            break;
                        }
                    }
                }
                const bool query_com_ext = !paths.empty() && !on_mounted_remote;
                const bool can_admin = (e && !e->is_directory && paths.size() <= 1 &&
                                        ops::CanRunAsAdminExtension(e->name));
                ctx_menu_.OpenForItem(h.param2, x, y, W, H, is_dir, is_arch, std::move(static_ext), query_com_ext,
                                      pane.is_search_view, clip_img, clip_txt, has_fclip, can_admin);
                if (query_com_ext) {
                    const uint64_t gen = ++next_shell_menu_gen_;
                    ctx_menu_.menu_gen = gen;
                    ctx_menu_.lazy_load_submenu = [this, gen](int menu_pos, std::vector<ShellExtSubItem>& out) {
                        return shell_menu_bridge_.LoadSubmenuSync(gen, menu_pos, out, 250);
                    };
                    // Pure non-blocking background fetch into "第三方扩展 ▸" (0ms main menu latency, zero jumping!)
                    shell_menu_bridge_.QueryAsync(gen, hwnd_, kMsgShellMenuReady, std::move(paths), false, ext_verbs);
                }
            }
            ctx_anim_.Snap(0.0f);
            ctx_anim_.target = 1.0f;
            KickAnimation();
            Render();
            return;
        }
    }

    // 2. Right-clicked on empty space inside a directory pane (right of columns or below list!)
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (h.rect.Contains(x, y) && h.kind == HitKind::PaneActivate) {
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            ws.active_pane = h.param;
            auto& pane = ws.panes[h.param];
            bool clip_hdrop = false, clip_img = false, clip_txt = false;
            remote::QueryWindowsClipboardDirectPasteFormats(clip_hdrop, clip_img, clip_txt);
            const bool has_fclip = clip_hdrop ||
                                   (remote_clipboard_.active && !remote_clipboard_.items.empty()) ||
                                   (recycle_clipboard_.active && !recycle_clipboard_.items.empty());
            const bool has_view_ov = core::HasCustomFolderViewOverride(settings_, ScopeKeyForPane(pane));
            if (IsPaneRemote(pane)) {
                ctx_menu_.OpenForRemoteEmpty(h.param, x, y, W, H, clip_img, clip_txt, has_fclip,
                                             static_cast<int>(pane.group_by), pane.AnyGroupCollapsed(),
                                             static_cast<int>(pane.sort_field), pane.sort_asc, has_view_ov);
                ctx_anim_.Snap(0.0f);
                ctx_anim_.target = 1.0f;
                KickAnimation();
                Render();
                return;
            }
            if (pane.IsRecycleBin()) {
                ctx_menu_.OpenForRecycleBinEmpty(h.param, x, y, W, H, !pane.entries.empty(),
                                                 static_cast<int>(pane.sort_field), pane.sort_asc, has_view_ov);
                ctx_anim_.Snap(0.0f);
                ctx_anim_.target = 1.0f;
                KickAnimation();
                Render();
                return;
            }
            if (pane.current_path.empty()) {
                ctx_menu_.OpenForHomeEmpty(h.param, x, y, W, H);
                ctx_anim_.Snap(0.0f);
                ctx_anim_.target = 1.0f;
                KickAnimation();
                Render();
                return;
            }
            if (!pane.current_path.empty()) {
                const bool ext_verbs = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                auto static_ext = pane.is_search_view
                    ? std::vector<StaticShellVerb>{}
                    : GetCachedStaticShellVerbs(StaticVerbScope::DirectoryBackground, ext_verbs);
                ctx_menu_.OpenForEmpty(h.param, x, y, W, H, std::move(static_ext), !pane.is_search_view,
                                       !pane.is_search_view && clip_img, !pane.is_search_view && clip_txt, has_fclip,
                                       static_cast<int>(pane.group_by), pane.AnyGroupCollapsed(),
                                       static_cast<int>(pane.sort_field), pane.sort_asc, has_view_ov);
                if (!pane.is_search_view) {
                    const uint64_t gen = ++next_shell_menu_gen_;
                    ctx_menu_.menu_gen = gen;
                    ctx_menu_.lazy_load_submenu = [this, gen](int menu_pos, std::vector<ShellExtSubItem>& out) {
                        return shell_menu_bridge_.LoadSubmenuSync(gen, menu_pos, out, 250);
                    };
                    shell_menu_bridge_.QueryAsync(gen, hwnd_, kMsgShellMenuReady, {pane.current_path}, true, ext_verbs);
                }
                ctx_anim_.Snap(0.0f);
                ctx_anim_.target = 1.0f;
                KickAnimation();
                Render();
                return;
            }
        }
    }
}

void BlinkWindow::OnMButtonUp(float x, float y) {
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x, y)) continue;
        if (h.kind == HitKind::TabSelect) {
            if (tabs_.size() > 1) CloseTabAt(h.param, true);
            return;
        }
        if (tabs_.size() >= 10) return;
        if (h.kind == HitKind::FileItem) {
            const auto& pane = tabs_[static_cast<size_t>(active_tab_)].panes[h.param2];
            const auto* e = pane.EntryAtVisible(h.param);
            if (e && e->is_directory) {
                const std::wstring full = pane.FullPathAtVisible(h.param);
                const bool from_remote = IsPaneRemote(pane);
                const int from_ridx = pane.remote_idx;
                TabWorkspace nw;
                nw.panes[0].view_mode = settings_.default_view;
                nw.panes[1].view_mode = settings_.default_view;
                nw.panes[0].group_by = settings_.group_by;
                nw.panes[1].group_by = settings_.group_by;
                tabs_.push_back(std::move(nw));
                active_tab_ = static_cast<int>(tabs_.size()) - 1;
                if (from_remote) BrowseRemoteProfileInPane(active_tab_, 0, from_ridx, full);
                else NavigatePane(active_tab_, 0, full, true);
                SyncPaneWatchers();
                KickAnimation();
                Render();
            }
            return;
        }
        if (h.kind == HitKind::SidebarDrive || h.kind == HitKind::HomeDriveCard) {
            std::wstring target;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (h.param >= 0 && h.param < static_cast<int>(drives_.size())) {
                    target = drives_[static_cast<size_t>(h.param)].root;
                }
            }
            if (!target.empty()) {
                TabWorkspace nw;
                nw.panes[0].view_mode = settings_.default_view;
                nw.panes[1].view_mode = settings_.default_view;
                nw.panes[0].group_by = settings_.group_by;
                nw.panes[1].group_by = settings_.group_by;
                tabs_.push_back(std::move(nw));
                active_tab_ = static_cast<int>(tabs_.size()) - 1;
                NavigatePane(active_tab_, 0, target, true);
                SyncPaneWatchers();
                KickAnimation();
                Render();
            }
            return;
        }
        if (h.kind == HitKind::SidebarPlace || h.kind == HitKind::HomePlaceCard) {
            std::wstring target;
            {
                std::lock_guard<std::mutex> lock(data_mutex_);
                if (h.param >= 0 && h.param < static_cast<int>(places_.size())) {
                    target = places_[static_cast<size_t>(h.param)].path;
                }
            }
            TabWorkspace nw;
            nw.panes[0].view_mode = settings_.default_view;
            nw.panes[1].view_mode = settings_.default_view;
            nw.panes[0].group_by = settings_.group_by;
            nw.panes[1].group_by = settings_.group_by;
            tabs_.push_back(std::move(nw));
            active_tab_ = static_cast<int>(tabs_.size()) - 1;
            NavigatePane(active_tab_, 0, target, true);
            SyncPaneWatchers();
            KickAnimation();
            Render();
            return;
        }
        if (h.kind == HitKind::SidebarPinnedItem) {
            TabWorkspace nw;
            nw.panes[0].view_mode = settings_.default_view;
            nw.panes[1].view_mode = settings_.default_view;
            nw.panes[0].group_by = settings_.group_by;
            nw.panes[1].group_by = settings_.group_by;
            tabs_.push_back(std::move(nw));
            active_tab_ = static_cast<int>(tabs_.size()) - 1;
            OpenPinnedFavorite(h.param, active_tab_, 0);
            SyncPaneWatchers();
            KickAnimation();
            Render();
            return;
        }
    }
}

void BlinkWindow::OnMouseWheel(int delta, float x, float y) {
    const float step = -static_cast<float>(delta) / 120.0f * 104.0f;
    if (show_theme_drawer_ && drawer_rect_.Contains(x, y)) {
        if (drawer_max_scroll_ > 0.5f) {
            drawer_scroll_y_ = std::clamp(drawer_scroll_y_ + step * 0.65f, 0.0f, drawer_max_scroll_);
            Render();
        }
        return;
    }
    if (sidebar_rect_.Contains(x, y)) {
        if (sidebar_max_scroll_ > 0.0f) {
            sidebar_scroll_y_ = std::clamp(sidebar_scroll_y_ + step * 0.65f, 0.0f, sidebar_max_scroll_);
            Render();
        }
        return;
    }
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    int target_pane = ws.split_mode ? ws.active_pane : 0;
    if (ws.split_mode) {
        if (ws.panes[0].viewport_rect.Contains(x, y)) target_pane = 0;
        else if (ws.panes[1].viewport_rect.Contains(x, y)) target_pane = 1;
    }
    auto& pane = ws.panes[target_pane];
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    if (ctrl && settings_.ctrl_wheel_zoom) {
        const float dir = (delta > 0) ? 0.10f : -0.10f;
        const float nz = std::clamp(settings_.view_zoom + dir, 0.75f, 1.60f);
        if (std::abs(nz - settings_.view_zoom) > 0.005f) {
            settings_.view_zoom = nz;
            core::SaveSettings(settings_);
            status_toast_ = L"视图缩放：" + std::to_wstring(static_cast<int>(nz * 100.0f + 0.5f)) + L"%";
            Render();
        }
        return;
    }
    if (shift && settings_.shift_wheel_view) {
        const int cur = static_cast<int>(pane.view_mode);
        const int next = (delta > 0) ? ((cur + 2) % 3) : ((cur + 1) % 3);
        pane.view_mode = static_cast<core::ViewMode>(next);
        PersistPaneViewPrefs(pane, core::ViewApplyScope::CurrentOnly);
        const wchar_t* vnames[] = {L"详细信息", L"网格 / 缩略图", L"紧凑列表"};
        status_toast_ = std::wstring(L"已切换查看方式：") + vnames[next];
        Render();
        return;
    }
    pane.scroll_y.target = std::clamp(pane.scroll_y.target + step, 0.0f, pane.max_scroll);
    KickAnimation();
}

void BlinkWindow::OnKeyDown(WPARAM vk) {
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const uint32_t vku = static_cast<uint32_t>(vk);
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    auto& pane = ws.Active();
    const int active_p = ws.split_mode ? ws.active_pane : 0;

    auto match = [&](const char* id) {
        return core::MatchesShortcut(settings_, id, vku, ctrl, shift, alt);
    };

    if (match("address_bar")) { BeginEditOverlay(EditOverlayMode::AddressBar); return; }
    if (match("filter")) { global_search_mode_ = false; BeginEditOverlay(EditOverlayMode::FilterBox); return; }
    if (match("global_search")) { global_search_mode_ = true; BeginEditOverlay(EditOverlayMode::FilterBox); return; }
    if (match("command_palette")) { cmd_palette_sel_ = 0; BeginEditOverlay(EditOverlayMode::CommandPalette); return; }
    if (match("select_all")) { pane.SelectAll(); Render(); return; }
    if (match("copy")) { CopySelected(false); return; }
    if (match("cut")) { CopySelected(true); return; }
    if (match("paste_as_text")) { PasteClipboardDirectToActivePane(2); return; }
    if (match("paste")) { PasteIntoActivePane(); return; }
    if (match("undo")) { UndoLastOp(); return; }
    if (match("redo")) { RedoLastOp(); return; }
    if (match("new_folder")) { CreateNewFolderInActivePane(); return; }
    if (match("rename")) { BeginRenameSelected(); return; }
    if (match("delete_item")) { DeleteSelected(false); return; }
    if (vku == VK_DELETE && shift && !ctrl && !alt) { DeleteSelected(true); return; }
    if (match("quick_preview")) {
        show_preview_pane_ = !show_preview_pane_;
        preview_anim_.target = show_preview_pane_ ? 1.0f : 0.0f;
        RefreshPreviewForSelection();
        KickAnimation();
        Render();
        return;
    }
    if (match("refresh")) { RefreshActivePane(); return; }
    if (match("split_pane") || (ctrl && !shift && !alt && vku == VK_OEM_5)) {
        SetSplitPaneEnabled(!ws.split_mode);
        return;
    }
    if (match("go_up")) { GoUp(); return; }
    if (match("zoom_reset")) {
        settings_.view_zoom = 1.0f;
        core::SaveSettings(settings_);
        status_toast_ = L"视图缩放已重置为 100%";
        Render();
        return;
    }
    if (match("new_tab") && tabs_.size() < 10) {
        TabWorkspace nw;
        nw.panes[0].view_mode = settings_.default_view;
        nw.panes[1].view_mode = settings_.default_view;
        nw.panes[0].group_by = settings_.group_by;
        nw.panes[1].group_by = settings_.group_by;
        tabs_.push_back(std::move(nw));
        active_tab_ = static_cast<int>(tabs_.size()) - 1;
        KickAnimation();
        Render();
        return;
    }
    if (match("reopen_tab")) {
        ReopenLastClosedTab();
        return;
    }
    if (match("new_window")) {
        SpawnInProcessWindow();
        return;
    }
    if (match("close_tab")) {
        if (tabs_.size() > 1) {
            CloseTabAt(active_tab_, true);
        } else {
            PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        }
        return;
    }
    if (ctrl && !shift && !alt && vku >= '1' && vku <= '9') {
        const int target = (vku == '9')
            ? static_cast<int>(tabs_.size()) - 1
            : static_cast<int>(vku - '1');
        if (target >= 0 && target < static_cast<int>(tabs_.size()) && target != active_tab_) {
            active_tab_ = target;
            SyncPaneWatchers();
            KickAnimation();
            Render();
        }
        return;
    }
    if (ctrl && vku == VK_TAB && tabs_.size() > 1) {
        active_tab_ = (active_tab_ + (shift ? static_cast<int>(tabs_.size()) - 1 : 1)) %
                      static_cast<int>(tabs_.size());
        SyncPaneWatchers();
        KickAnimation();
        Render();
        return;
    }
    if (ctrl && shift && !alt && vku == VK_RETURN) {
        if (pane.focused_row >= 0) ActivateVisibleItem(active_p, pane.focused_row, true);
        return;
    }
    if (ctrl || alt) return;

    const float row_h = ((pane.view_mode == core::ViewMode::Compact) ? 26.0f : 32.0f) *
                        std::clamp(settings_.view_zoom, 0.75f, 1.60f);
    switch (vk) {
        case VK_RETURN:
            if (pane.focused_row >= 0) ActivateVisibleItem(active_p, pane.focused_row);
            break;
        case VK_ESCAPE:
            if (ctx_menu_.open) { ctx_menu_.Close(); Render(); }
            else if (show_theme_drawer_) { show_theme_drawer_ = false; drawer_anim_.target = 0.0f; KickAnimation(); Render(); }
            else if (!pane.filter_text.empty()) { pane.SetFilter(L""); Render(); }
            else if (!pane.located_names_lower.empty()) { pane.ClearLocatedHighlight(); Render(); }
            break;
        case VK_UP:
            pane.ClearLocatedHighlight();
            pane.MoveFocus(-1, shift);
            pane.EnsureRowVisible(pane.focused_row, row_h, pane.viewport_rect.Height());
            RefreshPreviewForSelection();
            KickAnimation();
            Render();
            break;
        case VK_DOWN:
            pane.ClearLocatedHighlight();
            pane.MoveFocus(1, shift);
            pane.EnsureRowVisible(pane.focused_row, row_h, pane.viewport_rect.Height());
            RefreshPreviewForSelection();
            KickAnimation();
            Render();
            break;
        case VK_PRIOR:
            pane.ClearLocatedHighlight();
            pane.MoveFocus(-12, shift);
            pane.EnsureRowVisible(pane.focused_row, row_h, pane.viewport_rect.Height());
            KickAnimation();
            Render();
            break;
        case VK_NEXT:
            pane.ClearLocatedHighlight();
            pane.MoveFocus(12, shift);
            pane.EnsureRowVisible(pane.focused_row, row_h, pane.viewport_rect.Height());
            KickAnimation();
            Render();
            break;
        case VK_HOME:
            pane.ClearLocatedHighlight();
            pane.ClickRow(0, false, shift);
            pane.EnsureRowVisible(0, row_h, pane.viewport_rect.Height());
            KickAnimation();
            Render();
            break;
        case VK_END:
            if (!pane.visible_indices.empty()) {
                pane.ClearLocatedHighlight();
                const int last = static_cast<int>(pane.visible_indices.size()) - 1;
                pane.ClickRow(last, false, shift);
                pane.EnsureRowVisible(last, row_h, pane.viewport_rect.Height());
                KickAnimation();
                Render();
            }
            break;
        default:
            break;
    }
}

void BlinkWindow::OnTimer(UINT_PTR timer_id) {
    if (timer_id != kAnimTimerId) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const float dt = std::clamp(
        static_cast<float>(now.QuadPart - last_tick_qpc_) / static_cast<float>(opts_.qpc_freq),
        0.001f, 0.05f);
    last_tick_qpc_ = now.QuadPart;

    bool moving = tab_ind_x_.Step(dt, settings_.theme.animation) |
                  tab_ind_w_.Step(dt, settings_.theme.animation) |
                  drawer_anim_.Step(dt, settings_.theme.animation) |
                  preview_anim_.Step(dt, settings_.theme.animation) |
                  ctx_anim_.Step(dt, settings_.theme.animation) |
                  pane_enter_anim_[0].Step(dt, settings_.theme.animation) |
                  pane_enter_anim_[1].Step(dt, settings_.theme.animation);
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    moving |= ws.panes[0].scroll_y.Step(dt, settings_.theme.animation);
    if (ws.split_mode) {
        moving |= ws.panes[1].scroll_y.Step(dt, settings_.theme.animation);
    }
    if (home_drag_active_) {
        for (auto& sx : home_shift_x_) moving |= sx.Step(dt, settings_.theme.animation);
        for (auto& sy_s : home_shift_y_) moving |= sy_s.Step(dt, settings_.theme.animation);
    }
    if (transfer_active_) {
        transfer_phase_ = std::fmod(transfer_phase_ + dt * 1.15f, 1.0f);
        moving = true;
    }
    const uint64_t tick_ms = GetTickCount64();
    if (!ws.panes[0].located_names_lower.empty() && ws.panes[0].locate_anim_start_ms > 0 &&
        (tick_ms - ws.panes[0].locate_anim_start_ms) < 2600) {
        moving = true;
    }
    if (ws.split_mode && !ws.panes[1].located_names_lower.empty() && ws.panes[1].locate_anim_start_ms > 0 &&
        (tick_ms - ws.panes[1].locate_anim_start_ms) < 2600) {
        moving = true;
    }

    Render();
    if (!moving) {
        KillTimer(hwnd_, kAnimTimerId);
        animating_ = false;
    }
}

void BlinkWindow::SyncInlineEditHwndBounds() {
    if (!edit_hwnd_ || !IsInlineItemEditMode(edit_mode_)) return;
    const float s = host_.Dpi() / 96.0f;
    RECT target_px{-32000, -32000, -31880, -31976};
    if (inline_edit_tab_ == active_tab_ && inline_edit_pane_ >= 0 && inline_edit_pane_ <= 1 &&
        inline_edit_rect_.Width() > 4.0f && inline_edit_rect_.Height() > 4.0f) {
        const auto& epane = tabs_[static_cast<size_t>(active_tab_)].panes[inline_edit_pane_];
        ui::RectF clipped{};
        if (ui::ClipRectToViewport(inline_edit_rect_, epane.viewport_rect, clipped) &&
            clipped.Width() >= 24.0f && clipped.Height() >= 12.0f) {
            const int px = static_cast<int>((clipped.left + 4.0f) * s);
            const int py = static_cast<int>((clipped.top + 1.0f) * s);
            const int pw = std::max(24, static_cast<int>((clipped.Width() - 8.0f) * s));
            const int ph = std::max(14, static_cast<int>((clipped.Height() - 2.0f) * s));
            target_px = {px, py, px + pw, py + ph};
        }
    }
    if (target_px.left != last_edit_hwnd_px_.left ||
        target_px.top != last_edit_hwnd_px_.top ||
        target_px.right != last_edit_hwnd_px_.right ||
        target_px.bottom != last_edit_hwnd_px_.bottom) {
        last_edit_hwnd_px_ = target_px;
        MoveWindow(edit_hwnd_,
                   target_px.left,
                   target_px.top,
                   target_px.right - target_px.left,
                   target_px.bottom - target_px.top,
                   FALSE);
    }
}

void BlinkWindow::BeginEditOverlay(EditOverlayMode mode) {
    if (!edit_hwnd_ || mode == EditOverlayMode::None) return;
    if (edit_mode_ != EditOverlayMode::None) {
        CommitEditOverlay(false);
    }
    edit_mode_ = mode;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    auto& pane = ws.panes[active_p];
    const float s = host_.Dpi() / 96.0f;

    if (edit_font_) DeleteObject(edit_font_);
    edit_font_ = CreateFontW(
        -static_cast<int>(13.0f * s), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Segoe UI Variable Text");
    SendMessageW(edit_hwnd_, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font_), TRUE);

    std::wstring init_text;
    if (mode == EditOverlayMode::AddressBar) {
        if (IsPaneRemote(pane)) {
            const auto& rp = remotes_[static_cast<size_t>(pane.remote_idx)];
            const std::wstring scheme = (rp.protocol == remote::RemoteProtocol::Sftp) ? L"sftp://" : L"webdav://";
            const std::wstring rname = rp.name.empty() ? rp.endpoint : rp.name;
            init_text = scheme + rname + remote::NormalizeRemotePath(pane.remote_dir);
        } else {
            init_text = pane.current_path;
        }
    } else if (mode == EditOverlayMode::FilterBox) {
        init_text = pane.filter_text;
    } else if (IsInlineItemEditMode(mode)) {
        if (!rename_target_old_name_.empty()) {
            init_text = rename_target_old_name_;
        } else if (pane.focused_row >= 0) {
            if (const auto* e = pane.EntryAtVisible(pane.focused_row)) init_text = e->name;
        }
    }
    SetWindowTextW(edit_hwnd_, init_text.c_str());

    if (IsInlineItemEditMode(mode)) {
        pane_enter_anim_[active_p].Snap(1.0f);
        if (inline_edit_vis_row_ >= 0 &&
            static_cast<size_t>(inline_edit_vis_row_) < pane.vis_item_top.size() &&
            pane.pending_center_row < 0) {
            const float it_y = pane.vis_item_top[static_cast<size_t>(inline_edit_vis_row_)];
            const float it_h = std::max(24.0f, pane.vis_item_height[static_cast<size_t>(inline_edit_vis_row_)]);
            const float vp_h = std::max(40.0f, pane.viewport_rect.Height());
            const float cur_sy = std::clamp(pane.scroll_y.value, 0.0f, pane.max_scroll);
            if (it_y < cur_sy || (it_y + it_h) > (cur_sy + vp_h)) {
                pane.pending_center_row = inline_edit_vis_row_;
            }
        }
        inline_edit_rect_ = {};
        last_edit_hwnd_px_ = {-32000, -32000, -31880, -31976};
        MoveWindow(edit_hwnd_, -32000, -32000, 120, 24, FALSE);
    } else {
        const ui::RectF& r = (mode == EditOverlayMode::FilterBox) ? filter_box_rect_ : addr_bar_rect_;
        MoveWindow(edit_hwnd_,
                   static_cast<int>((r.left + 8.0f) * s),
                   static_cast<int>((r.top + 6.0f) * s),
                   static_cast<int>(std::max(40.0f, r.Width() - 16.0f) * s),
                   static_cast<int>(std::max(18.0f, r.Height() - 12.0f) * s),
                   TRUE);
    }
    ShowWindow(edit_hwnd_, SW_SHOW);
    SetFocus(edit_hwnd_);
    if (IsInlineItemEditMode(mode)) {
        const size_t stem_len = core::ComputeRenameStemLength(init_text, rename_target_is_dir_);
        SendMessageW(edit_hwnd_, EM_SETSEL, 0, static_cast<LPARAM>(stem_len));
    } else {
        SendMessageW(edit_hwnd_, EM_SETSEL, 0, -1);
    }
    Render();
}

void BlinkWindow::CommitEditOverlay(bool apply) {
    if (edit_mode_ == EditOverlayMode::None || !edit_hwnd_) return;
    const EditOverlayMode mode = edit_mode_;
    const int edit_tab = inline_edit_tab_;
    const int edit_pane = inline_edit_pane_;
    edit_mode_ = EditOverlayMode::None;
    inline_edit_tab_ = -1;
    inline_edit_pane_ = -1;
    inline_edit_vis_row_ = -1;
    inline_edit_rect_ = {};
    last_edit_hwnd_px_ = {};

    wchar_t buf[1024]{};
    GetWindowTextW(edit_hwnd_, buf, static_cast<int>(std::size(buf)));
    ShowWindow(edit_hwnd_, SW_HIDE);
    SetFocus(hwnd_);

    if ((mode == EditOverlayMode::RemoteNewFolderBox || mode == EditOverlayMode::RemoteNewTextFileBox) &&
        edit_tab >= 0 && edit_tab < static_cast<int>(tabs_.size()) &&
        edit_pane >= 0 && edit_pane <= 1) {
        tabs_[static_cast<size_t>(edit_tab)].panes[edit_pane].RemoveRemoteInlineDrafts();
    }

    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int active_p = ws.split_mode ? ws.active_pane : 0;
    if (apply) {
        if (mode == EditOverlayMode::CommandPalette) {
            ExecuteCommandPaletteIndex(cmd_palette_sel_);
            return;
        }
        if (mode == EditOverlayMode::AddressBar) {
            std::wstring addr = buf;
            while (!addr.empty() && (addr.front() == L' ' || addr.front() == L'\t')) addr.erase(addr.begin());
            while (!addr.empty() && (addr.back() == L' ' || addr.back() == L'\t')) addr.pop_back();

            // Support editing remote paths directly:
            //   1) "/vol2/movies" while already in a remote connection
            //   2) "sftp://NAS/vol2" or "webdav://NAS/dav" (also forgiving backslashes/spaces)
            std::wstring low = core::ToLowerFast(addr);
            for (auto& ch : low) if (ch == L'\\') ch = L'/';
            if (low == L"cmd" || low == L"wt" || low == L"powershell" || low == L"pwsh") {
                OpenTerminalInActivePane(low);
                return;
            }
            if (remote::IsRemoteLocationUri(addr)) {
                int matched = -1;
                std::wstring rdir;
                std::wstring host_tok;
                if (remote::TryParseRemoteLocationUri(addr, remotes_, ws.panes[active_p].remote_idx,
                                                      matched, rdir, &host_tok) &&
                    matched >= 0) {
                    BrowseRemoteProfileInPane(active_tab_, active_p, matched, rdir);
                } else {
                    status_toast_ = L"未找到匹配的远端连接：" + (host_tok.empty() ? addr : host_tok);
                    Render();
                }
            } else if (IsPaneRemote(ws.panes[active_p]) &&
                       !addr.empty() && (addr.front() == L'/' || addr.front() == L'\\')) {
                BrowseRemoteProfileInPane(active_tab_, active_p, ws.panes[active_p].remote_idx, remote::NormalizeRemotePath(addr));
            } else {
                NavigatePane(active_tab_, active_p, addr, true);
            }
        } else if (mode == EditOverlayMode::FilterBox) {
            if (global_search_mode_) RunGlobalSearch(buf);
            else { ws.panes[active_p].SetFilter(buf); Render(); }
        } else if (mode == EditOverlayMode::RenameBox) {
            CommitRenameText(buf);
        } else if (mode == EditOverlayMode::RemoteNewFolderBox) {
            CommitRemoteNewFolder(buf);
        } else if (mode == EditOverlayMode::RemoteNewTextFileBox) {
            CommitRemoteNewTextFile(buf);
        }
    } else {
        rename_target_path_.clear();
        rename_target_old_name_.clear();
        rename_target_remote_idx_ = -1;
        rename_target_is_dir_ = false;
        rename_is_fresh_local_create_ = false;
        Render();
    }
    if (edit_tab == active_tab_ && edit_pane >= 0 && edit_pane <= 1 && deferred_watcher_refresh_[edit_pane]) {
        deferred_watcher_refresh_[edit_pane] = false;
        auto& dp = tabs_[static_cast<size_t>(edit_tab)].panes[edit_pane];
        if (!dp.IsRemote() && !dp.current_path.empty() && !dp.is_search_view && !dp.is_loading) {
            RefreshExpandedSidebarNodesForLocalDir(dp.current_path);
            NavigatePane(edit_tab, edit_pane, dp.current_path, false);
        }
    }
}

void BlinkWindow::ApplySliderDrag(int slider_id, float x_dip, bool persist) {
    const ui::RectF* tr = nullptr;
    if (slider_id == 1) tr = &glass_slider_rect_;
    else if (slider_id == 2) tr = &opacity_slider_rect_;
    else if (slider_id == 3) tr = &wp_clarity_slider_rect_;
    else if (slider_id == 4) tr = &wp_opacity_slider_rect_;
    else if (slider_id == 5) tr = &wp_fps_slider_rect_;
    if (!tr || tr->Width() <= 1.0f) return;

    const float t = std::clamp((x_dip - tr->left) / tr->Width(), 0.0f, 1.0f);
    if (slider_id == 1) {
        settings_.theme.glass_intensity = 0.10f + 0.90f * t;
    } else if (slider_id == 2) {
        settings_.theme.surface_opacity = 0.10f + 0.90f * t;
    } else if (slider_id == 3) {
        settings_.wallpaper_clarity = t; // 0.0 = max blur, 1.0 = 100% razor sharp
        if (host_.HasVideoLayer()) {
            const float blur_sigma = (1.0f - std::clamp(settings_.wallpaper_clarity, 0.0f, 1.0f)) * 18.0f;
            host_.UpdateVideoLayerLayout(animated_wallpaper_.OutputWidth(), animated_wallpaper_.OutputHeight(),
                                         settings_.wallpaper_opacity, blur_sigma);
        }
    } else if (slider_id == 4) {
        settings_.wallpaper_opacity = 0.10f + 0.90f * t;
        if (host_.HasVideoLayer()) {
            const float blur_sigma = (1.0f - std::clamp(settings_.wallpaper_clarity, 0.0f, 1.0f)) * 18.0f;
            host_.UpdateVideoLayerLayout(animated_wallpaper_.OutputWidth(), animated_wallpaper_.OutputHeight(),
                                         settings_.wallpaper_opacity, blur_sigma);
        }
    } else if (slider_id == 5) {
        const int max_fps = std::clamp(animated_wallpaper_.NativeFps(), 10, 120);
        const int span = std::max(1, max_fps - 10);
        settings_.wallpaper_fps = std::clamp(10 + static_cast<int>(t * static_cast<float>(span) + 0.5f), 10, max_fps);
        animated_wallpaper_.UpdateConfig({
            (!opts_.is_inprocess_child) && settings_.wallpaper_video_audio,
            settings_.wallpaper_pause_mode,
            settings_.wallpaper_fps
        });
    }
    palette_ = core::ResolvePalette(settings_.theme);
    if (persist) {
        core::SaveSettings(settings_);
    }
    Render();
}

void BlinkWindow::UpdateFocusBackdropState(bool window_active, HWND other_hwnd) {
    window_is_active_ = window_active;
    bool should_be_opaque = false;
    if (!window_active) {
        HWND fg = (other_hwnd && other_hwnd != hwnd_) ? other_hwnd : GetForegroundWindow();
        if (fg && fg != hwnd_) {
            wchar_t cls[64]{};
            GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
            const bool is_desktop = (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                                     wcscmp(cls, L"Shell_TrayWnd") == 0);
            if (!is_desktop) {
                // Only disable frosted glass when a true fullscreen app (covering full monitor
                // including taskbar) takes over — keep Acrylic/Mica alive alongside maximized apps!
                RECT fr{};
                MONITORINFO mi{sizeof(mi)};
                if (GetWindowRect(fg, &fr) &&
                    GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) {
                    const RECT& mr = mi.rcMonitor;
                    if (fr.left <= mr.left && fr.top <= mr.top &&
                        fr.right >= mr.right && fr.bottom >= mr.bottom) {
                        should_be_opaque = true;
                    }
                }
            }
        }
    }
    if (inactive_opaque_ != should_be_opaque) {
        inactive_opaque_ = should_be_opaque;
        RefreshTheme(false);
        Render();
    }
}

void BlinkWindow::RefreshTheme(bool persist) {
    core::ThemeConfig effective = settings_.theme;
    core::BackdropMode effective_backdrop = settings_.theme.backdrop;
    if (inactive_opaque_) {
        effective.backdrop = core::BackdropMode::Solid;
        effective.surface_opacity = 1.0f;
    }
    palette_ = core::ResolvePalette(effective);
    if (inactive_opaque_) {
        palette_.window_tint.a = 1.0f;
    }
    host_.ApplyWindowBackdrop(hwnd_, effective_backdrop, palette_.is_dark,
                              settings_.theme.glass_intensity, settings_.theme.surface_opacity,
                              inactive_opaque_);
    if (opts_.is_primary_instance) {
        const auto live_pal = core::ResolvePalette(settings_.theme);
        SyncSettingsDialogTheme(settings_.theme, live_pal);
        quick_search_bar_.ApplyTheme(settings_.theme, live_pal);
        SyncShareManagerDialogTheme(settings_.theme, live_pal);
        SyncRemoteManagerDialogTheme(settings_.theme, live_pal);
    }
    if (persist) {
        core::SaveSettings(settings_);
    }
}

void BlinkWindow::KickAnimation() {
    if (!hwnd_) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    last_tick_qpc_ = now.QuadPart;
    if (!animating_) {
        SetTimer(hwnd_, kAnimTimerId, 8, nullptr);
        animating_ = true;
    }
}

void BlinkWindow::UpdateMarqueeSelection() {
    if (!marquee_active_) return;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    auto& pane = ws.panes[marquee_pane_];
    if (pane.selected.size() != pane.visible_indices.size()) {
        pane.selected.assign(pane.visible_indices.size(), 0);
    }
    if (marquee_base_sel_.size() == pane.selected.size()) {
        pane.selected = marquee_base_sel_;
    } else {
        std::fill(pane.selected.begin(), pane.selected.end(), static_cast<uint8_t>(0));
    }

    const float ml = std::min(marquee_start_x_, marquee_cur_x_);
    const float mr = std::max(marquee_start_x_, marquee_cur_x_);
    const float mt = std::min(marquee_start_y_, marquee_cur_y_);
    const float mb = std::max(marquee_start_y_, marquee_cur_y_);
    if (mr - ml < 3.0f && mb - mt < 3.0f) return;

    int last_hit = -1;
    for (const auto& h : hits_) {
        if (h.kind != HitKind::FileItem || h.param2 != marquee_pane_) continue;
        const bool overlaps = !(h.rect.right < ml || h.rect.left > mr ||
                                h.rect.bottom < mt || h.rect.top > mb);
        if (overlaps && h.param >= 0 && h.param < static_cast<int>(pane.selected.size())) {
            pane.selected[static_cast<size_t>(h.param)] = 1;
            last_hit = h.param;
        }
    }
    if (last_hit >= 0) {
        pane.focused_row = last_hit;
    }
}

bool BlinkWindow::ResolveDropTarget(float x_dip, float y_dip, std::wstring& out_dir, ui::RectF& out_rect) const {
    if (active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) return false;
    const auto& ws = tabs_[static_cast<size_t>(active_tab_)];

    // Check per-pane hit targets so dual-pane Local <-> Remote drops resolve accurately
    for (int i = static_cast<int>(hits_.size()) - 1; i >= 0; --i) {
        const auto& h = hits_[static_cast<size_t>(i)];
        if (!h.rect.Contains(x_dip, y_dip)) continue;
        if (h.kind == HitKind::FileItem && h.param2 >= 0 && h.param2 < 2) {
            const auto& pane = ws.panes[h.param2];
            if (h.param >= 0 && h.param < static_cast<int>(pane.visible_indices.size())) {
                const uint32_t eidx = pane.visible_indices[static_cast<size_t>(h.param)];
                if (!pane.IsRecycleBin() && eidx < pane.entries.size() && pane.entries[eidx].is_directory) {
                    if (IsPaneRemote(pane)) {
                        const std::wstring base = remote::NormalizeRemotePath(pane.remote_dir);
                        const std::wstring joined = (base == L"/") ? (L"/" + pane.entries[eidx].name)
                                                                   : (base + L"/" + pane.entries[eidx].name);
                        out_dir = L"__BLINK_REMOTE__:" + std::to_wstring(pane.remote_idx) +
                                  L":" + remote::NormalizeRemotePath(joined);
                        out_rect = h.rect;
                        return true;
                    }
                    std::wstring p = (eidx < pane.entry_full_paths.size())
                        ? pane.entry_full_paths[eidx]
                        : core::JoinPath(pane.current_path, pane.entries[eidx].name);
                    if (!p.empty()) {
                        out_dir = std::move(p);
                        out_rect = h.rect;
                        return true;
                    }
                }
            }
        }
        if (h.kind == HitKind::SidebarTreeItem &&
            h.param >= 0 && h.param < static_cast<int>(sidebar_tree_rows_.size())) {
            const auto& row = sidebar_tree_rows_[static_cast<size_t>(h.param)];
            if (row.remote_idx >= 0 && row.remote_idx < static_cast<int>(remotes_.size())) {
                out_dir = L"__BLINK_REMOTE__:" + std::to_wstring(row.remote_idx) + L":" +
                          remote::NormalizeRemotePath(row.full_path);
                out_rect = h.rect;
                return true;
            }
            if (row.remote_idx < 0 && !row.full_path.empty()) {
                out_dir = row.full_path;
                out_rect = h.rect;
                return true;
            }
        }
        if (h.kind == HitKind::SidebarPinnedItem &&
            h.param >= 0 && h.param < static_cast<int>(settings_.pinned_folders.size())) {
            const std::wstring& pf = settings_.pinned_folders[static_cast<size_t>(h.param)];
            std::wstring rname, rdir;
            if (DecodeRemotePin(pf, rname, rdir)) {
                for (int k = 0; k < static_cast<int>(remotes_.size()); ++k) {
                    if (_wcsicmp(remotes_[static_cast<size_t>(k)].name.c_str(), rname.c_str()) == 0) {
                        out_dir = L"__BLINK_REMOTE__:" + std::to_wstring(k) + L":" +
                                  remote::NormalizeRemotePath(rdir);
                        out_rect = h.rect;
                        return true;
                    }
                }
            } else if (!pf.empty()) {
                out_dir = pf;
                out_rect = h.rect;
                return true;
            }
        }
        if ((h.kind == HitKind::SidebarDrive || h.kind == HitKind::HomeDriveCard) && h.param >= 0) {
            std::lock_guard<std::mutex> lock(data_mutex_);
            if (h.param < static_cast<int>(drives_.size()) && !drives_[static_cast<size_t>(h.param)].root.empty()) {
                out_dir = drives_[static_cast<size_t>(h.param)].root;
                out_rect = h.rect;
                return true;
            }
        }
        if ((h.kind == HitKind::SidebarPlace || h.kind == HitKind::HomePlaceCard) && h.param >= 0) {
            std::lock_guard<std::mutex> lock(data_mutex_);
            if (h.param < static_cast<int>(places_.size())) {
                const std::wstring& p = places_[static_cast<size_t>(h.param)].path;
                const bool allow_rb = !internal_remote_drag_active_ && !internal_recycle_drag_active_;
                if (!p.empty() && (!core::IsRecycleBinPath(p) || allow_rb)) {
                    out_dir = p;
                    out_rect = h.rect;
                    return true;
                }
            }
        }
        if ((h.kind == HitKind::SidebarRemoteItem || h.kind == HitKind::HomeRemoteCard) &&
            h.param >= 0 && h.param < static_cast<int>(remotes_.size())) {
            const auto& rprof = remotes_[static_cast<size_t>(h.param)];
            out_dir = L"__BLINK_REMOTE__:" + std::to_wstring(h.param) + L":" +
                      remote::NormalizeRemotePath(rprof.remote_root.empty() ? L"/" : rprof.remote_root);
            out_rect = h.rect;
            return true;
        }
        if (h.kind == HitKind::PaneActivate && h.param >= 0 && h.param < 2) {
            const auto& pane = ws.panes[h.param];
            if (IsPaneRemote(pane)) {
                out_dir = L"__BLINK_REMOTE__:" + std::to_wstring(pane.remote_idx) +
                          L":" + remote::NormalizeRemotePath(pane.remote_dir);
                out_rect = h.rect;
                return true;
            }
            const bool allow_rb = !internal_remote_drag_active_ && !internal_recycle_drag_active_;
            if (!pane.is_search_view && !pane.current_path.empty() && (!pane.IsRecycleBin() || allow_rb)) {
                out_dir = pane.current_path;
                out_rect = h.rect;
                return true;
            }
        }
    }
    return false;
}

void BlinkWindow::RegisterOleDropTarget() {
    if (!hwnd_ || drop_target_) return;
    DropTargetCallbacks cb;

    auto screen_to_dip = [this](POINT spt) -> std::pair<float, float> {
        ScreenToClient(hwnd_, &spt);
        const float dpi = static_cast<float>(GetDpiForWindow(hwnd_));
        const float scale = (dpi > 0.0f) ? (96.0f / dpi) : 1.0f;
        return {static_cast<float>(spt.x) * scale, static_cast<float>(spt.y) * scale};
    };

    auto pick_effect = [](DWORD key_state, DWORD allowed, const std::vector<std::wstring>& paths,
                          const std::wstring& dest_dir) -> DWORD {
        const bool ctrl = (key_state & MK_CONTROL) != 0;
        const bool shift = (key_state & MK_SHIFT) != 0;
        if (ctrl && (allowed & DROPEFFECT_COPY)) return DROPEFFECT_COPY;
        if (shift && (allowed & DROPEFFECT_MOVE)) return DROPEFFECT_MOVE;
        // Explorer convention: same volume => Move, cross-volume => Copy
        bool same_vol = (!paths.empty() && paths[0].size() >= 2 && dest_dir.size() >= 2 &&
                         towupper(paths[0][0]) == towupper(dest_dir[0]) &&
                         paths[0][1] == L':' && dest_dir[1] == L':');
        if (same_vol && (allowed & DROPEFFECT_MOVE)) return DROPEFFECT_MOVE;
        if (allowed & DROPEFFECT_COPY) return DROPEFFECT_COPY;
        return (allowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
    };

    auto parse_remote_dest = [](const std::wstring& dest, int& out_ridx, std::wstring& out_rdir) -> bool {
        static constexpr wchar_t kPrefix[] = L"__BLINK_REMOTE__:";
        if (!dest.starts_with(kPrefix)) return false;
        const std::wstring rest = dest.substr(std::wcslen(kPrefix));
        const size_t colon = rest.find(L':');
        if (colon == std::wstring::npos) return false;
        try {
            out_ridx = std::stoi(rest.substr(0, colon));
        } catch (...) {
            return false;
        }
        out_rdir = rest.substr(colon + 1);
        return true;
    };

    cb.on_over = [this, screen_to_dip, pick_effect, parse_remote_dest](POINT spt, DWORD ks, DWORD allowed,
                                                                       const std::vector<std::wstring>& paths) -> DWORD {
        const auto [x, y] = screen_to_dip(spt);
        std::wstring dest;
        ui::RectF rect{};
        if (!ResolveDropTarget(x, y, dest, rect)) {
            if (drop_hover_active_) {
                drop_hover_active_ = false;
                Render();
            }
            return DROPEFFECT_NONE;
        }
        const bool is_internal_remote =
            (!paths.empty() && paths[0] == kInternalRemoteDragSentinel && internal_remote_drag_active_);
        const bool is_internal_recycle = (!paths.empty() && internal_recycle_drag_active_);
        const bool is_recycle_dest = core::IsRecycleBinPath(dest);
        int dst_ridx = -1;
        std::wstring dst_rdir;
        const bool is_remote_drop = parse_remote_dest(dest, dst_ridx, dst_rdir);
        const bool ctrl = (ks & MK_CONTROL) != 0;
        const bool shift = (ks & MK_SHIFT) != 0;

        DWORD eff = DROPEFFECT_COPY;
        std::wstring label;
        if (is_recycle_dest) {
            if (is_internal_remote || is_internal_recycle || paths.empty()) {
                if (drop_hover_active_) {
                    drop_hover_active_ = false;
                    Render();
                }
                return DROPEFFECT_NONE;
            }
            eff = (allowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE
                : ((allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE);
            if (eff == DROPEFFECT_NONE) return DROPEFFECT_NONE;
            label = L"移入回收站";
        } else if (is_internal_recycle) {
            // Dragging items OUT of Recycle Bin into Blink local or remote destination:
            // default to Move/Restore out of Recycle Bin (hold Ctrl to Copy while keeping in Recycle Bin).
            const bool want_copy = ctrl && !shift;
            eff = want_copy
                ? ((allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_MOVE)
                : ((allowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : DROPEFFECT_COPY);
            if (is_remote_drop) {
                label = (eff == DROPEFFECT_MOVE ? L"从回收站还原并上传到 " : L"从回收站上传到 ") + dst_rdir;
            } else {
                const size_t sep = dest.find_last_of(L"\\/");
                const std::wstring leaf = (sep != std::wstring::npos && sep + 1 < dest.size()) ? dest.substr(sep + 1) : dest;
                label = (eff == DROPEFFECT_MOVE ? L"从回收站还原到 " : L"从回收站复制到 ") + leaf;
            }
        } else if (is_internal_remote) {
            if (is_remote_drop) {
                const bool same_remote = (dst_ridx == internal_remote_drag_src_idx_);
                if (same_remote) {
                    const std::wstring norm_dst = remote::NormalizeRemotePath(dst_rdir);
                    bool invalid_self = false;
                    bool all_same_parent = !internal_remote_drag_items_.empty();
                    for (const auto& it : internal_remote_drag_items_) {
                        const std::wstring norm_src = remote::NormalizeRemotePath(it.remote_path);
                        if (it.is_directory && IsRemotePathInsideOrEqual(norm_dst, norm_src)) {
                            invalid_self = true;
                            break;
                        }
                        const size_t sl = norm_src.find_last_of(L'/');
                        const std::wstring parent = (sl == std::wstring::npos || sl == 0) ? L"/" : norm_src.substr(0, sl);
                        if (parent != norm_dst) all_same_parent = false;
                    }
                    if (invalid_self || (all_same_parent && !ctrl)) {
                        if (drop_hover_active_) {
                            drop_hover_active_ = false;
                            Render();
                        }
                        return DROPEFFECT_NONE;
                    }
                }
                if (ctrl) eff = DROPEFFECT_COPY;
                else if (shift || same_remote) eff = DROPEFFECT_MOVE;
                else eff = DROPEFFECT_COPY;
                label = (eff == DROPEFFECT_MOVE ? L"移动到 " : L"复制到 ") + dst_rdir;
            } else {
                eff = shift ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
                const size_t sep = dest.find_last_of(L"\\/");
                const std::wstring leaf = (sep != std::wstring::npos && sep + 1 < dest.size()) ? dest.substr(sep + 1) : dest;
                label = (eff == DROPEFFECT_MOVE ? L"移动到 " : L"复制到 ") + leaf;
            }
        } else if (is_remote_drop) {
            eff = shift ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
            label = (eff == DROPEFFECT_MOVE ? L"移动到 " : L"上传到 ") + dst_rdir;
        } else {
            const std::wstring norm_dst = core::ToLowerFast(core::NormalizeDirectoryPath(dest));
            bool invalid_self = norm_dst.empty();
            bool all_same_parent = !paths.empty();
            for (const auto& sp : paths) {
                const std::wstring norm_src = core::ToLowerFast(core::NormalizeDirectoryPath(sp));
                if (!norm_src.empty()) {
                    const std::wstring src_prefix = (norm_src.back() == L'\\') ? norm_src : (norm_src + L"\\");
                    if (norm_dst == norm_src || norm_dst.starts_with(src_prefix)) {
                        invalid_self = true;
                        break;
                    }
                }
                const std::wstring norm_par = core::ToLowerFast(core::NormalizeDirectoryPath(core::ParentDirectoryPath(sp)));
                if (norm_par != norm_dst) {
                    all_same_parent = false;
                }
            }
            eff = pick_effect(ks, allowed, paths, dest);
            if (invalid_self || (all_same_parent && eff == DROPEFFECT_MOVE)) {
                if (drop_hover_active_) {
                    drop_hover_active_ = false;
                    Render();
                }
                return DROPEFFECT_NONE;
            }
            const size_t sep = dest.find_last_of(L"\\/");
            const std::wstring leaf = (sep != std::wstring::npos && sep + 1 < dest.size()) ? dest.substr(sep + 1) : dest;
            label = (eff == DROPEFFECT_MOVE ? L"移动到 " : L"复制到 ") + leaf;
        }

        const bool changed = !drop_hover_active_ || drop_hover_label_ != label ||
                             std::abs(drop_hover_rect_.left - rect.left) > 0.5f ||
                             std::abs(drop_hover_rect_.top - rect.top) > 0.5f;
        drop_hover_active_ = true;
        drop_hover_rect_ = rect;
        drop_hover_label_ = label;
        if (changed) Render();
        return eff;
    };

    cb.on_leave = [this]() {
        if (drop_hover_active_) {
            drop_hover_active_ = false;
            Render();
        }
    };

    cb.on_drop = [this, screen_to_dip, pick_effect, parse_remote_dest](POINT spt, DWORD ks, DWORD allowed,
                                                                       const std::vector<std::wstring>& paths) -> DWORD {
        drop_hover_active_ = false;
        const auto [x, y] = screen_to_dip(spt);
        std::wstring dest;
        ui::RectF rect{};
        if (!ResolveDropTarget(x, y, dest, rect)) {
            Render();
            return DROPEFFECT_NONE;
        }
        const bool is_internal_remote =
            (!paths.empty() && paths[0] == kInternalRemoteDragSentinel && internal_remote_drag_active_);
        const bool is_internal_recycle = (!paths.empty() && internal_recycle_drag_active_);
        const bool is_recycle_dest = core::IsRecycleBinPath(dest);
        int dst_ridx = -1;
        std::wstring dst_rdir;
        const bool is_remote_drop = parse_remote_dest(dest, dst_ridx, dst_rdir);
        const bool ctrl = (ks & MK_CONTROL) != 0;
        const bool shift = (ks & MK_SHIFT) != 0;

        if (is_recycle_dest) {
            if (is_internal_remote || is_internal_recycle || paths.empty()) {
                Render();
                return DROPEFFECT_NONE;
            }
            std::vector<ops::RecycledItemRecord> recycled;
            const auto dres = ops::DeletePathsToRecycleBin(hwnd_, paths, &recycled);
            if (dres.ok) {
                for (const auto& sp : paths) {
                    folder_size_cache_.InvalidatePathAndAncestors(core::ParentDirectoryPath(sp));
                }
                if (!recycled.empty()) {
                    ops::UndoRecord urec;
                    urec.kind = ops::UndoKind::RecycleDelete;
                    urec.recycled_items = std::move(recycled);
                    undo_mgr_.Push(std::move(urec));
                }
                status_toast_ = L"已移入回收站 (" + std::to_wstring(paths.size()) + L" 项，Ctrl+Z 可撤销)";
            } else {
                status_toast_ = dres.message.empty() ? L"移入回收站失败" : dres.message;
            }
            RefreshAllLocalAndRecyclePanes();
            return (allowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        }

        if (is_internal_recycle) {
            if (is_remote_drop && (dst_ridx < 0 || dst_ridx >= static_cast<int>(remotes_.size()))) {
                Render();
                return DROPEFFECT_NONE;
            }
            const bool want_copy = ctrl && !shift;
            const DWORD eff = want_copy
                ? ((allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_MOVE)
                : ((allowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : DROPEFFECT_COPY);
            internal_recycle_drag_dropped_ = true;
            internal_recycle_drop_is_remote_ = is_remote_drop;
            internal_recycle_drop_ridx_ = dst_ridx;
            internal_recycle_drop_dest_ = is_remote_drop ? dst_rdir : dest;
            internal_recycle_drop_consume_ = (eff == DROPEFFECT_MOVE);
            return eff;
        }

        if (is_internal_remote) {
            auto items = internal_remote_drag_items_;
            const auto src_prof = internal_remote_drag_profile_;
            if (is_remote_drop) {
                if (dst_ridx < 0 || dst_ridx >= static_cast<int>(remotes_.size())) {
                    Render();
                    return DROPEFFECT_NONE;
                }
                const bool same_remote = (dst_ridx == internal_remote_drag_src_idx_);
                const bool is_move = ctrl ? false : (shift || same_remote);
                if (same_remote) {
                    const std::wstring norm_dst = remote::NormalizeRemotePath(dst_rdir);
                    bool all_same_parent = !items.empty();
                    for (const auto& it : items) {
                        const std::wstring norm_src = remote::NormalizeRemotePath(it.remote_path);
                        if (it.is_directory && IsRemotePathInsideOrEqual(norm_dst, norm_src)) {
                            Render();
                            return DROPEFFECT_NONE;
                        }
                        const size_t sl = norm_src.find_last_of(L'/');
                        const std::wstring parent = (sl == std::wstring::npos || sl == 0) ? L"/" : norm_src.substr(0, sl);
                        if (parent != norm_dst) all_same_parent = false;
                    }
                    if (all_same_parent && is_move) {
                        Render();
                        return DROPEFFECT_NONE;
                    }
                }
                internal_remote_drag_dropped_ = true;
                StartRemoteToRemoteTransfer(src_prof, std::move(items),
                                            remotes_[static_cast<size_t>(dst_ridx)], dst_rdir, is_move);
                return is_move ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
            }
            internal_remote_drag_dropped_ = true;
            const bool is_move = shift;
            StartRemoteToLocalTransfer(src_prof, std::move(items), dest, is_move);
            return is_move ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        }

        if (is_remote_drop) {
            const bool is_move = shift;
            UploadLocalFilesToRemote(paths, dst_rdir, dst_ridx, is_move);
            return is_move ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        }

        const DWORD eff = pick_effect(ks, allowed, paths, dest);
        if (eff == DROPEFFECT_NONE) {
            Render();
            return DROPEFFECT_NONE;
        }
        const bool is_move = (eff == DROPEFFECT_MOVE);
        {
            const std::wstring norm_dst = core::ToLowerFast(core::NormalizeDirectoryPath(dest));
            bool invalid_self = norm_dst.empty();
            bool all_same_parent = !paths.empty();
            for (const auto& sp : paths) {
                const std::wstring norm_src = core::ToLowerFast(core::NormalizeDirectoryPath(sp));
                if (!norm_src.empty()) {
                    const std::wstring src_prefix = (norm_src.back() == L'\\') ? norm_src : (norm_src + L"\\");
                    if (norm_dst == norm_src || norm_dst.starts_with(src_prefix)) {
                        invalid_self = true;
                        break;
                    }
                }
                const std::wstring norm_par = core::ToLowerFast(core::NormalizeDirectoryPath(core::ParentDirectoryPath(sp)));
                if (norm_par != norm_dst) {
                    all_same_parent = false;
                }
            }
            if (invalid_self || (all_same_parent && is_move)) {
                Render();
                return DROPEFFECT_NONE;
            }
        }
        StartAsyncTransfer(paths, dest, is_move);
        return eff;
    };

    IDropTarget* dt = CreateBlinkDropTarget(std::move(cb));
    if (SUCCEEDED(RegisterDragDrop(hwnd_, dt))) {
        drop_target_ = dt;
    } else {
        dt->Release();
    }
}

void BlinkWindow::RevokeOleDropTarget() {
    if (drop_target_) {
        if (hwnd_) RevokeDragDrop(hwnd_);
        static_cast<IDropTarget*>(drop_target_)->Release();
        drop_target_ = nullptr;
    }
}

void BlinkWindow::SyncPaneWatchers() {
    if (!hwnd_ || active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) {
        pane_watchers_[0].Stop();
        pane_watchers_[1].Stop();
        return;
    }
    const auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    HWND target = hwnd_;
    for (int p = 0; p < 2; ++p) {
        const bool active_pane_visible = (p == 0) || ws.split_mode;
        const auto& pane = ws.panes[p];
        if (active_pane_visible && !pane.IsRemote() &&
            !pane.current_path.empty() && !pane.is_search_view &&
            !core::IsPotentiallySlowOrVirtualPath(pane.current_path) &&
            !remote::IsPathOnMountedRemoteDrive(pane.current_path)) {
            pane_watchers_[p].Watch(pane.current_path, [target, p]() {
                PostMessageW(target, kMsgDirChanged, static_cast<WPARAM>(p), 0);
            });
        } else {
            pane_watchers_[p].Stop();
        }
    }
    SyncShellSelectFolder();
}

void BlinkWindow::SyncShellSelectFolder(bool force_reregister) {
    if (!hwnd_ || is_spare_ || shutting_down_.load(std::memory_order_relaxed) ||
        opts_.measure_startup || !opts_.bench_dir.empty() ||
        active_tab_ < 0 || active_tab_ >= static_cast<int>(tabs_.size())) {
        shell_select_bridge_.UpdateCurrentFolder(L"", false);
        return;
    }
    const auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (!pane.IsRemote() && !pane.is_search_view && !pane.IsRecycleBin() && !pane.current_path.empty()) {
        shell_select_bridge_.UpdateCurrentFolder(pane.current_path, force_reregister);
    } else {
        shell_select_bridge_.UpdateCurrentFolder(L"", false);
    }
}

void BlinkWindow::SaveTabSession() {
    if (opts_.measure_startup || !opts_.bench_dir.empty()) return;
    auto serialize_pane_loc = [&](const FilePane& p) -> std::wstring {
        if (p.is_search_view) {
            if (p.saved_remote_idx_before_search >= 0 &&
                p.saved_remote_idx_before_search < static_cast<int>(remotes_.size())) {
                return remote::FormatRemoteLocationUri(
                    remotes_[static_cast<size_t>(p.saved_remote_idx_before_search)],
                    p.saved_remote_dir_before_search);
            }
            return p.current_path;
        }
        if (IsPaneRemote(p)) {
            return remote::FormatRemoteLocationUri(remotes_[static_cast<size_t>(p.remote_idx)], p.remote_dir);
        }
        return p.current_path;
    };
    settings_.session_tabs.clear();
    for (const auto& t : tabs_) {
        settings_.session_tabs.push_back(serialize_pane_loc(t.panes[0]));
    }
    settings_.session_active_tab = std::clamp(active_tab_, 0, std::max(0, static_cast<int>(tabs_.size()) - 1));
    if (active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
        const auto& ws = tabs_[static_cast<size_t>(active_tab_)];
        settings_.split_pane = ws.split_mode;
        settings_.session_split_right_path = ws.split_mode ? serialize_pane_loc(ws.panes[1]) : L"";
    }
    core::SaveSettings(settings_);
}

void BlinkWindow::InitTrayIcon() {
    if (tray_added_ || !hwnd_) return;
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = kMsgTrayIcon;
    nid.hIcon = static_cast<HICON>(LoadImageW(
        GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wcsncpy_s(nid.szTip, L"Blink 文件管理器（右键打开设置与共享中心）", _TRUNCATE);
    if (Shell_NotifyIconW(NIM_ADD, &nid) || Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        tray_added_ = true;
    }
    if (nid.hIcon) DestroyIcon(nid.hIcon);
}

void BlinkWindow::EnsureTrayIconWithRetry() {
    if (!hwnd_) return;
    InitTrayIcon();
    if (tray_added_) {
        if (tray_retry_timer_active_) {
            KillTimer(hwnd_, kTrayRetryTimerId);
            tray_retry_timer_active_ = false;
        }
        tray_retry_count_ = 0;
        return;
    }
    if (!tray_retry_timer_active_) {
        tray_retry_count_ = 0;
        if (SetTimer(hwnd_, kTrayRetryTimerId, 1500, nullptr) != 0) {
            tray_retry_timer_active_ = true;
        }
    }
}

void BlinkWindow::WakeWindowToFront() {
    if (!hwnd_) return;
    const bool was_hidden = !IsWindowVisible(hwnd_);
    opts_.start_minimized = false;
    if (was_hidden) {
        ui::ShowGlassWindow(hwnd_, SW_SHOW, [this]() { Render(); }, &host_);
        if (opts_.is_primary_instance && !opts_.measure_startup && opts_.bench_dir.empty() && !g_spare_window) {
            SetTimer(hwnd_, kSpareWarmTimerId, 400, nullptr);
        }
    } else if (IsIconic(hwnd_)) {
        ShowWindow(hwnd_, SW_RESTORE);
    }
    ForceWindowToForeground(hwnd_);
    SyncShellSelectFolder(true);
    Render();
}

void BlinkWindow::RemoveTrayIcon() {
    if (tray_retry_timer_active_ && hwnd_) {
        KillTimer(hwnd_, kTrayRetryTimerId);
        tray_retry_timer_active_ = false;
    }
    if (!tray_added_ || !hwnd_) return;
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = hwnd_;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    tray_added_ = false;
}

void BlinkWindow::ShowTrayContextMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kCmdOpen = 1001;
    constexpr UINT kCmdNewWin = 1008;
    constexpr UINT kCmdSettings = 1007;
    constexpr UINT kCmdAppearance = 1002;
    constexpr UINT kCmdShare = 1003;
    constexpr UINT kCmdIndex = 1004;
    constexpr UINT kCmdToggleDefaultFm = 1009;
    constexpr UINT kCmdToggleAutoStart = 1010;
    constexpr UINT kCmdToggleTray = 1005;
    constexpr UINT kCmdExit = 1006;

    const bool cur_autostart = IsBlinkAutoStartEnabled();
    AppendMenuW(menu, MF_STRING, kCmdOpen, L"打开 Blink");
    AppendMenuW(menu, MF_STRING, kCmdNewWin, L"新建 Blink 窗口");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdSettings, L"Blink 设置中心…");
    AppendMenuW(menu, MF_STRING, kCmdAppearance, L"外观与个性化设置…");
    AppendMenuW(menu, MF_STRING, kCmdShare, L"Blink 共享中心…");
    AppendMenuW(menu, MF_STRING, kCmdIndex, L"重建全盘索引…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (is_default_fm_ ? MF_CHECKED : 0),
                kCmdToggleDefaultFm, L"设为 Windows 默认文件管理器");
    AppendMenuW(menu, MF_STRING | (cur_autostart ? MF_CHECKED : 0),
                kCmdToggleAutoStart, L"开机自动启动 Blink（静默托盘）");
    AppendMenuW(menu, MF_STRING | (settings_.close_action == 2 ? MF_CHECKED : 0),
                kCmdToggleTray, L"关闭按钮：最小化到系统托盘");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"退出 Blink");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);

    auto bring_front = [&]() {
        WakeWindowToFront();
    };
    switch (cmd) {
        case kCmdOpen:
            bring_front();
            break;
        case kCmdNewWin:
            SpawnInProcessWindow();
            break;
        case kCmdSettings:
            bring_front();
            OpenSettingsCenter();
            break;
        case kCmdAppearance:
            bring_front();
            show_theme_drawer_ = true;
            drawer_anim_.target = 1.0f;
            KickAnimation();
            Render();
            break;
        case kCmdShare:
            bring_front();
            OpenShareManager();
            break;
        case kCmdIndex:
            bring_front();
            RebuildIndexAsync();
            break;
        case kCmdToggleDefaultFm: {
            std::wstring msg;
            const bool want_on = !is_default_fm_;
            settings_.prefer_default_fm = want_on;
            settings_.prefer_default_fm_set = true;
            core::SaveSettings(settings_);
            SetBlinkDefaultFileManager(want_on, true, &msg);
            is_default_fm_ = IsBlinkDefaultFileManager();
            status_toast_ = msg;
            Render();
            break;
        }
        case kCmdToggleAutoStart: {
            std::wstring msg;
            SetBlinkAutoStart(!cur_autostart, &msg, settings_.prefer_default_fm);
            status_toast_ = msg;
            Render();
            break;
        }
        case kCmdToggleTray:
            settings_.close_action = (settings_.close_action == 2) ? 1 : 2;
            core::SaveSettings(settings_);
            status_toast_ = (settings_.close_action == 2)
                ? L"已开启：点击关闭按钮时最小化到系统托盘"
                : L"已切换：点击关闭按钮时直接退出 Blink";
            Render();
            break;
        case kCmdExit:
            CloseAllBlinkInstances();
            break;
        default:
            break;
    }
}

void BlinkWindow::CloseAllBlinkInstances() {
    const UINT exit_msg = GetForceExitAllMsg();
    struct ExitCtx {
        HWND self;
        UINT msg;
    } ctx{hwnd_, exit_msg};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<ExitCtx*>(lp);
        if (w == c->self) return TRUE;
        wchar_t cls[64]{};
        if (GetClassNameW(w, cls, static_cast<int>(std::size(cls))) > 0 &&
            wcscmp(cls, L"BlinkV2MainWindowClass") == 0) {
            PostMessageW(w, c->msg, 0, 0);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    force_exit_ = true;
    DestroyWindow(hwnd_);
}

void BlinkWindow::HandleCloseRequest() {
    if (force_exit_ || !opts_.is_primary_instance || opts_.measure_startup || !opts_.bench_dir.empty()) {
        DestroyWindow(hwnd_);
        return;
    }
    if (settings_.close_action == 0) {
        const int ans = MessageBoxW(
            hwnd_,
            L"按下关闭按钮时，你希望 Blink 执行什么操作？\n\n"
            L"• 是：最小化到系统托盘后台常驻（保留文件共享 / 剪贴板同步，秒开窗口）\n"
            L"• 否：直接关闭并退出 Blink\n"
            L"• 取消：暂不关闭\n\n"
            L"（后续随时可右键托盘图标或左上角 Blink 图标修改此设置）",
            L"Blink — 关闭按钮偏好设置",
            MB_YESNOCANCEL | MB_ICONQUESTION);
        if (ans == IDCANCEL) return;
        settings_.close_action = (ans == IDYES) ? 2 : 1;
        core::SaveSettings(settings_);
    }
    if (settings_.close_action == 2) {
        if (!tray_added_) EnsureTrayIconWithRetry();
        SaveTabSession();
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        DestroyWindow(hwnd_);
    }
}

void BlinkWindow::OpenSettingsCenter() {
    SettingsDialogCallbacks cbs;
    cbs.is_default_fm = is_default_fm_;
    cbs.is_autostart = IsBlinkAutoStartEnabled();
    {
        std::lock_guard<std::mutex> lock(data_mutex_);
        cbs.index_status_text = index_status_text_;
    }
    cbs.on_open_appearance = [this]() {
        if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        BringWindowToTop(hwnd_);
        show_theme_drawer_ = true;
        drawer_anim_.target = 1.0f;
        KickAnimation();
        Render();
    };
    cbs.on_open_share_center = [this]() {
        OpenShareManager();
    };
    cbs.on_rebuild_index = [this]() {
        RebuildIndexAsync();
    };
    cbs.on_check_update = [this]() {
        CheckForUpdatesAsync(true);
    };
    cbs.on_install_channel_update = [this](const UpdateCheckResult& info) {
        PromptInstallUpdate(info);
    };
    cbs.on_create_desktop_shortcut = [this]() {
        PromptCreateDesktopShortcutAndRelocate();
    };
    cbs.on_toggle_default_fm = [this](bool enable, std::wstring* out_msg) -> bool {
        settings_.prefer_default_fm = enable;
        settings_.prefer_default_fm_set = true;
        core::SaveSettings(settings_);
        SetBlinkDefaultFileManager(enable, true, out_msg);
        is_default_fm_ = IsBlinkDefaultFileManager();
        return is_default_fm_;
    };
    cbs.on_toggle_autostart = [this](bool enable, std::wstring* out_msg) -> bool {
        SetBlinkAutoStart(enable, out_msg, settings_.prefer_default_fm);
        return IsBlinkAutoStartEnabled();
    };

    cbs.on_apply = [this](const core::AppSettings& updated) {
        const bool old_hidden = settings_.show_hidden;
        const auto old_view = settings_.default_view;
        const bool hotkey_changed =
            (settings_.global_summon_enabled != updated.global_summon_enabled) ||
            !(settings_.global_summon_hotkey == updated.global_summon_hotkey) ||
            (settings_.quick_search_enabled != updated.quick_search_enabled) ||
            !(settings_.quick_search_hotkey == updated.quick_search_hotkey);
        const bool old_full_log = settings_.full_debug_log;
        settings_ = updated;
        core::SaveSettings(settings_);
        if (settings_.full_debug_log != old_full_log) {
            core::SetFullLogEnabled(settings_.full_debug_log);
            if (settings_.full_debug_log) {
                core::StartUiWatchdog(hwnd_);
                core::LogLine(L"APP", L"Full diagnostic log enabled from Settings Center");
            } else {
                core::StopUiWatchdog();
            }
        }
        if (hotkey_changed) {
            SyncGlobalSummonHotkey();
        }
        if (settings_.default_view != old_view && active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
            tabs_[static_cast<size_t>(active_tab_)].Active().view_mode = settings_.default_view;
        }
        if (settings_.show_hidden != old_hidden) {
            RefreshActivePane();
        } else {
            Render();
        }
    };
    OpenModelessSettingsDialog(hwnd_, settings_, palette_, cbs);
}

void BlinkWindow::OpenRemoteManager() {
    RemoteManagerCallbacks cbs;
    cbs.get_profiles = [this]() { return remotes_; };
    cbs.on_add_remote = [this]() { AddRemoteConnection(); };
    cbs.on_open_remote = [this](int ridx) {
        if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
            ShowWindow(hwnd_, SW_SHOW);
            if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
            SetForegroundWindow(hwnd_);
            BrowseRemoteProfile(ridx, remotes_[static_cast<size_t>(ridx)].remote_root);
        }
    };
    cbs.on_open_mounted_drive = [this](const std::wstring& drv) {
        if (!drv.empty() && active_tab_ >= 0 && active_tab_ < static_cast<int>(tabs_.size())) {
            ShowWindow(hwnd_, SW_SHOW);
            if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
            SetForegroundWindow(hwnd_);
            auto& ws = tabs_[static_cast<size_t>(active_tab_)];
            const int active_p = ws.split_mode ? ws.active_pane : 0;
            NavigatePane(active_tab_, active_p, drv + L"\\", true);
        }
    };
    cbs.on_edit_remote = [this](int ridx) {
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
                RefreshRemoteManagerDialogIfOpen(status_toast_);
                Render();
            }
        }
    };
    cbs.on_delete_remote = [this](int ridx) {
        if (ridx >= 0 && ridx < static_cast<int>(remotes_.size())) {
            const auto prof = remotes_[static_cast<size_t>(ridx)];
            remote::ClearWatchedRemoteEditsForProfile(prof);
            remote::UnmountRemoteDrive(prof.name);
            remote::DeleteRemoteCredential(remote::CredentialKeyForProfile(prof));
            remotes_.erase(remotes_.begin() + ridx);
            ClearRemoteProfileReferences(ridx);
            remote::SaveRemoteProfiles(remotes_);
            status_toast_ = L"已删除远端连接：" + prof.name;
            QueryDrivesAsync();
            RefreshRemoteManagerDialogIfOpen(status_toast_);
            Render();
        }
    };
    cbs.on_toggle_mount = [this](int ridx) {
        ToggleMountRemoteProfile(ridx);
    };
    OpenModelessRemoteManagerDialog(hwnd_, settings_.theme, core::ResolvePalette(settings_.theme), cbs);
}

void BlinkWindow::SyncGlobalSummonHotkey() {
    if (!hwnd_ || !opts_.is_primary_instance || opts_.measure_startup) return;
    if (global_hotkey_registered_) {
        UnregisterHotKey(hwnd_, kGlobalSummonHotkeyId);
        global_hotkey_registered_ = false;
    }
    if (settings_.global_summon_enabled && settings_.global_summon_hotkey.vk != 0) {
        UINT mods = MOD_NOREPEAT;
        if (settings_.global_summon_hotkey.ctrl) mods |= MOD_CONTROL;
        if (settings_.global_summon_hotkey.shift) mods |= MOD_SHIFT;
        if (settings_.global_summon_hotkey.alt) mods |= MOD_ALT;
        if (mods != MOD_NOREPEAT &&
            RegisterHotKey(hwnd_, kGlobalSummonHotkeyId, mods, settings_.global_summon_hotkey.vk)) {
            global_hotkey_registered_ = true;
        }
    }

    if (quick_search_hotkey_registered_) {
        UnregisterHotKey(hwnd_, kQuickSearchHotkeyId);
        quick_search_hotkey_registered_ = false;
    }
    if (settings_.quick_search_enabled && settings_.quick_search_hotkey.vk != 0) {
        UINT mods = MOD_NOREPEAT;
        if (settings_.quick_search_hotkey.ctrl) mods |= MOD_CONTROL;
        if (settings_.quick_search_hotkey.shift) mods |= MOD_SHIFT;
        if (settings_.quick_search_hotkey.alt) mods |= MOD_ALT;
        if (mods != MOD_NOREPEAT &&
            RegisterHotKey(hwnd_, kQuickSearchHotkeyId, mods, settings_.quick_search_hotkey.vk)) {
            quick_search_hotkey_registered_ = true;
        }
    }
}

void BlinkWindow::ExpandFromQuickSearch(const std::wstring& query) {
    if (!hwnd_) return;
    if (!IsWindowVisible(hwnd_)) {
        ui::ShowGlassWindow(hwnd_, SW_SHOW, [this]() { Render(); }, &host_);
    } else {
        if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        BringWindowToTop(hwnd_);
    }
    if (!query.empty()) {
        global_search_mode_ = true;
        RunGlobalSearch(query);
    } else {
        Render();
    }
}

void BlinkWindow::RevealTargetsInPane(int tab_idx, int pane_idx,
                                      const std::wstring& parent_dir,
                                      const std::vector<std::wstring>& leaf_names,
                                      bool push_history) {
    if (tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    if (pane_idx < 0 || pane_idx > 1) return;

    const std::wstring norm_dir = core::ExpandLocalShortPath(parent_dir);
    auto& pane = tabs_[static_cast<size_t>(tab_idx)].panes[pane_idx];
    std::unordered_set<std::wstring> low_targets;
    std::vector<std::wstring> clean_names;
    for (const auto& nm : leaf_names) {
        if (nm.empty()) continue;
        clean_names.push_back(nm);
        low_targets.insert(core::ToLowerFast(nm));
    }
    if (norm_dir.empty() || clean_names.empty()) {
        pane.ClearLocatedHighlight();
        NavigatePane(tab_idx, pane_idx, norm_dir, push_history);
        return;
    }

    const bool same_loaded_dir = (!pane.IsRemote() && !pane.is_search_view &&
                                  !pane.is_loading && !pane.entries.empty() &&
                                  core::ToLowerFast(core::ExpandLocalShortPath(pane.current_path)) == core::ToLowerFast(norm_dir));
    if (same_loaded_dir) {
        if (!pane.filter_text.empty()) {
            pane.SetFilter(L"");
        }
        int first_vi = -1;
        std::fill(pane.selected.begin(), pane.selected.end(), static_cast<uint8_t>(0));
        for (size_t vi = 0; vi < pane.visible_indices.size(); ++vi) {
            const auto& e = pane.entries[pane.visible_indices[vi]];
            if (low_targets.find(e.name_lower) != low_targets.end()) {
                pane.selected[vi] = 1;
                if (first_vi < 0) first_vi = static_cast<int>(vi);
            }
        }
        if (first_vi >= 0) {
            pane.located_names_lower = std::move(low_targets);
            pane.locate_anim_start_ms = GetTickCount64();
            pane.focused_row = first_vi;
            pane.anchor_row = first_vi;
            pane.pending_center_row = first_vi;
            if (push_history) pane.PushHistory(norm_dir);
            SyncPaneWatchers();
            if (tab_idx == active_tab_) {
                RefreshPreviewForSelection();
                KickAnimation();
                Render();
            }
            return;
        }
    }

    pane.located_names_lower = std::move(low_targets);
    pane.locate_anim_start_ms = GetTickCount64();
    pane.pending_select_names = std::move(clean_names);
    if (!pane.IsRemote() && !pane.is_search_view && pane.is_loading &&
        core::ToLowerFast(core::ExpandLocalShortPath(pane.current_path)) == core::ToLowerFast(norm_dir)) {
        pane.preserve_scroll_next_load = false;
        return;
    }
    NavigatePane(tab_idx, pane_idx, norm_dir, push_history);
}

void BlinkWindow::RevealTargetInBlink(const std::wstring& target_path) {
    if (!hwnd_ || target_path.empty()) return;
    if (!IsWindowVisible(hwnd_)) {
        ui::ShowGlassWindow(hwnd_, SW_SHOW, [this]() { Render(); }, &host_);
    } else {
        ForceWindowToForeground(hwnd_);
    }
    global_search_mode_ = false;
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    const int p_idx = ws.split_mode ? ws.active_pane : 0;
    std::wstring parent_dir, leaf_name;
    if (core::SplitRevealTarget(target_path, parent_dir, leaf_name) && !leaf_name.empty()) {
        RevealTargetsInPane(active_tab_, p_idx, parent_dir, {leaf_name}, true);
    } else {
        ws.panes[p_idx].ClearLocatedHighlight();
        NavigatePane(active_tab_, p_idx, parent_dir.empty() ? target_path : parent_dir, true);
    }
}

void BlinkWindow::ReleaseDriveHandles(wchar_t drive_letter) {
    const wchar_t target = static_cast<wchar_t>(towupper(drive_letter));
    bool navigated_any = false;
    for (size_t ti = 0; ti < tabs_.size(); ++ti) {
        for (int pi = 0; pi < 2; ++pi) {
            auto& p = tabs_[ti].panes[pi];
            if (!p.IsRemote() && p.current_path.size() >= 2 && p.current_path[1] == L':' &&
                static_cast<wchar_t>(towupper(p.current_path[0])) == target) {
                if (static_cast<int>(ti) == active_tab_) {
                    pane_watchers_[pi].Stop();
                }
                p.current_path.clear();
                p.entries.clear();
                p.visible_indices.clear();
                p.selected.clear();
                navigated_any = true;
            }
        }
    }
    if (navigated_any) {
        status_toast_ = std::wstring(L"已释放驱动器 ") + target + L": 并返回主页";
        Render();
    }
}

ops::ConflictResolution BlinkWindow::PromptTransferConflictFromWorker(const ops::TransferConflictInfo& info) {
    if (shutting_down_.load(std::memory_order_relaxed) ||
        transfer_cancel_.load(std::memory_order_relaxed) ||
        !hwnd_ || !IsWindow(hwnd_)) {
        return {ops::ConflictAction::Cancel, false};
    }
    const DWORD ui_tid = GetWindowThreadProcessId(hwnd_, nullptr);
    if (GetCurrentThreadId() == ui_tid) {
        return ShowBlinkConflictDialog(hwnd_, info, settings_.theme, palette_);
    }

    auto req = std::make_shared<TransferConflictUiReq>();
    req->info = info;
    auto* heap_ref = new std::shared_ptr<TransferConflictUiReq>(req);
    if (!PostMessageW(hwnd_, kMsgTransferConflictPrompt, 0, reinterpret_cast<LPARAM>(heap_ref))) {
        delete heap_ref;
        return {ops::ConflictAction::Cancel, false};
    }
    std::unique_lock<std::mutex> lk(req->mu);
    while (!req->done) {
        if (shutting_down_.load(std::memory_order_relaxed) ||
            transfer_cancel_.load(std::memory_order_relaxed) ||
            !IsWindow(hwnd_)) {
            return {ops::ConflictAction::Cancel, false};
        }
        req->cv.wait_for(lk, std::chrono::milliseconds(100));
    }
    return req->result;
}

void BlinkWindow::OpenSshTerminalForRemoteProfile(const remote::RemoteProfile& prof,
                                                  const std::wstring& remote_dir,
                                                  const std::wstring& preferred_shell) {
    if (prof.protocol != remote::RemoteProtocol::Sftp) {
        status_toast_ = L"WebDAV 存储不支持交互式远程终端（SFTP 连接可直接打开 SSH 终端）";
        Render();
        return;
    }
    if (!remote::IsSafeSshToken(prof.endpoint) ||
        (!prof.username.empty() && !remote::IsSafeSshToken(prof.username))) {
        status_toast_ = L"该 SFTP 服务器地址或用户名包含特殊字符，无法直接拼接 SSH 命令";
        Render();
        return;
    }

    const uint16_t port = prof.port ? prof.port : 22;
    const std::wstring rdir = remote::NormalizeRemotePath(remote_dir);
    std::wstring escaped_rdir;
    escaped_rdir.reserve(rdir.size() + 8);
    for (wchar_t ch : rdir) {
        if (ch == L'\'') escaped_rdir += L"'\\''";
        else if (ch >= 32 && ch != L'"' && ch != L'`' && ch != L'$') escaped_rdir.push_back(ch);
    }
    if (escaped_rdir.empty()) escaped_rdir = L"/";

    std::wstring ssh_args = L"-t -p " + std::to_wstring(port);
    if (!prof.key_path.empty() && prof.key_path.find(L'"') == std::wstring::npos) {
        ssh_args += L" -i \"" + prof.key_path + L"\"";
    }
    const std::wstring target_host = prof.username.empty()
        ? prof.endpoint
        : (prof.username + L"@" + prof.endpoint);
    ssh_args += L" " + target_host + L" \"cd '" + escaped_rdir + L"' 2>/dev/null; exec ${SHELL:-/bin/sh} -l\"";

    bool launched = false;
    if (preferred_shell.empty() || preferred_shell == L"wt") {
        const std::wstring wt_args = L"ssh.exe " + ssh_args;
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", L"wt.exe", wt_args.c_str(), nullptr, SW_SHOWNORMAL)) > 32) {
            launched = true;
        }
    }
    if (!launched) {
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", L"ssh.exe", ssh_args.c_str(), nullptr, SW_SHOWNORMAL)) > 32) {
            launched = true;
        }
    }
    status_toast_ = launched
        ? (L"已打开远程 SSH 终端：" + target_host + L":" + rdir)
        : L"无法启动系统 OpenSSH 客户端 (ssh.exe)";
    Render();
}

void BlinkWindow::OpenTerminalInActivePane(const std::wstring& shell_cmd) {
    auto& pane = tabs_[static_cast<size_t>(active_tab_)].Active();
    if (IsPaneRemote(pane)) {
        OpenSshTerminalForRemoteProfile(remotes_[static_cast<size_t>(pane.remote_idx)], pane.remote_dir, shell_cmd);
        return;
    }
    std::wstring dir = !pane.current_path.empty() ? pane.current_path : L"";
    if (dir.empty() || pane.IsRecycleBin()) {
        wchar_t prof[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH) > 0) dir = prof;
    }
    if (shell_cmd == L"wt") {
        const std::wstring args = dir.empty() ? std::wstring{} : (L"-d \"" + dir + L"\"");
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd_, L"open", L"wt.exe", args.empty() ? nullptr : args.c_str(),
                                                    dir.empty() ? nullptr : dir.c_str(), SW_SHOWNORMAL)) <= 32) {
            ShellExecuteW(hwnd_, L"open", L"powershell.exe", nullptr,
                          dir.empty() ? nullptr : dir.c_str(), SW_SHOWNORMAL);
        }
    } else {
        const std::wstring exe = (shell_cmd == L"cmd") ? L"cmd.exe"
                               : (shell_cmd == L"pwsh") ? L"pwsh.exe" : L"powershell.exe";
        ShellExecuteW(hwnd_, L"open", exe.c_str(), nullptr,
                      dir.empty() ? nullptr : dir.c_str(), SW_SHOWNORMAL);
    }
    status_toast_ = L"已在当前目录打开终端：" + shell_cmd;
    Render();
}

void BlinkWindow::ExecuteCommandPaletteIndex(int filtered_idx) {
    struct PaletteSpec { const wchar_t* title; const wchar_t* keys; };
    static const PaletteSpec kSpecs[] = {
        {L"切换视图：照片墙（原比例瀑布流）", L"photowall 照片墙 瀑布流"},
        {L"切换视图：网格 / 缩略图",           L"grid 网格 缩略图"},
        {L"切换视图：详细信息",                L"details 详细 列表"},
        {L"切换视图：紧凑列表",                L"compact 紧凑"},
        {L"开关左右分屏",                      L"split 分屏 双栏"},
        {L"开关双栏目录差异对比",              L"compare diff 对比 差异"},
        {L"在当前目录打开 Windows Terminal",   L"wt terminal 终端"},
        {L"在当前目录打开命令提示符",          L"cmd 命令行 终端"},
        {L"在当前目录打开 PowerShell",         L"powershell pwsh 终端"},
        {L"打开外观与毛玻璃抽屉",              L"theme 外观 玻璃 aero 镂空"},
        {L"打开 Blink 设置中心",               L"settings 设置 快捷键"},
        {L"打开 Blink 共享中心",               L"share 共享 局域网 webdav"},
        {L"打开远端存储与本地挂载",            L"remote sftp nas 挂载"},
        {L"新建文件夹",                        L"new folder 新建文件夹"},
        {L"开关显示隐藏文件",                  L"hidden 隐藏文件"},
        {L"重建全盘秒搜索引 (BLK6)",           L"index 索引 重建"},
        {L"检查软件更新",                      L"update 更新"},
        {L"分组依据：不分组",                  L"group none 不分组 取消分组"},
        {L"分组依据：按修改日期",              L"group date 分组 日期 今天 昨天"},
        {L"分组依据：按文件类型",              L"group type 分组 类型"},
        {L"分组依据：按文件大小",              L"group size 分组 大小 体积"},
        {L"分组依据：按名称首字母（支持拼音）",L"group initial pinyin 分组 首字母 拼音"},
        {L"开关计算并显示文件夹大小",          L"folder size 文件夹大小 目录体积 占比"},
        {L"将剪贴板截图粘贴为 PNG 文件",       L"paste image png 截图 粘贴图片"},
        {L"将剪贴板文本粘贴为 TXT 文件",       L"paste text txt 剪贴板文本 落盘"},
        {L"排序方式：按名称（自然版本号/拼音）",L"sort name 排序 名称 版本 拼音"},
        {L"排序方式：按修改时间",              L"sort time date 排序 修改时间 日期"},
        {L"排序方式：按文件大小",              L"sort size 排序 大小 体积"},
        {L"排序方式：按文件类型",              L"sort type ext 排序 类型 扩展名"},
        {L"视图与排序：套用到当前及子文件夹",  L"view scope subtree 子文件夹 视图作用域"},
        {L"视图与排序：设为全局默认",          L"view scope global 全局默认 视图作用域"},
    };
    wchar_t qbuf[256]{};
    if (edit_hwnd_) GetWindowTextW(edit_hwnd_, qbuf, static_cast<int>(std::size(qbuf)));
    const std::wstring qlow = core::ToLowerFast(qbuf);
    if (edit_mode_ == EditOverlayMode::CommandPalette) {
        edit_mode_ = EditOverlayMode::None;
        if (edit_hwnd_) ShowWindow(edit_hwnd_, SW_HIDE);
        SetFocus(hwnd_);
    }

    std::vector<int> matched;
    for (int i = 0; i < static_cast<int>(std::size(kSpecs)); ++i) {
        if (qlow.empty() ||
            core::ToLowerFast(kSpecs[i].title).find(qlow) != std::wstring::npos ||
            core::ToLowerFast(kSpecs[i].keys).find(qlow) != std::wstring::npos) {
            matched.push_back(i);
        }
    }
    if (filtered_idx < 0 || filtered_idx >= static_cast<int>(matched.size())) { Render(); return; }
    const int cmd_id = matched[static_cast<size_t>(filtered_idx)];
    auto& ws = tabs_[static_cast<size_t>(active_tab_)];
    switch (cmd_id) {
        case 0: ws.Active().view_mode = core::ViewMode::PhotoWall; PersistPaneViewPrefs(ws.Active()); break;
        case 1: ws.Active().view_mode = core::ViewMode::Grid;      PersistPaneViewPrefs(ws.Active()); break;
        case 2: ws.Active().view_mode = core::ViewMode::Details;   PersistPaneViewPrefs(ws.Active()); break;
        case 3: ws.Active().view_mode = core::ViewMode::Compact;   PersistPaneViewPrefs(ws.Active()); break;
        case 4:
            SetSplitPaneEnabled(!ws.split_mode);
            return;
        case 5:
            if (!ws.split_mode) {
                SetSplitPaneEnabled(true);
            }
            compare_mode_ = !compare_mode_;
            status_toast_ = compare_mode_ ? L"已开启双栏目录差异对比" : L"已关闭双栏目录对比";
            break;
        case 6: OpenTerminalInActivePane(L"wt"); return;
        case 7: OpenTerminalInActivePane(L"cmd"); return;
        case 8: OpenTerminalInActivePane(L"powershell"); return;
        case 9: show_theme_drawer_ = !show_theme_drawer_; drawer_anim_.target = show_theme_drawer_ ? 1.0f : 0.0f; KickAnimation(); break;
        case 10: OpenSettingsCenter(); return;
        case 11: OpenShareManager(); return;
        case 12: OpenRemoteManager(); return;
        case 13: CreateNewFolderInActivePane(); return;
        case 14: settings_.show_hidden = !settings_.show_hidden; core::SaveSettings(settings_); RefreshActivePane(); return;
        case 15: RebuildIndexAsync(); return;
        case 16: CheckForUpdatesAsync(true); return;
        case 17: ApplyGroupByModeToActivePane(core::GroupByMode::None); return;
        case 18: ApplyGroupByModeToActivePane(core::GroupByMode::ModifiedDate); return;
        case 19: ApplyGroupByModeToActivePane(core::GroupByMode::FileType); return;
        case 20: ApplyGroupByModeToActivePane(core::GroupByMode::FileSize); return;
        case 21: ApplyGroupByModeToActivePane(core::GroupByMode::NameInitial); return;
        case 22: ExecuteContextAction(CtxAction::ToggleFolderSizes); return;
        case 23: PasteClipboardDirectToActivePane(1); return;
        case 24: PasteClipboardDirectToActivePane(2); return;
        case 25: ApplySortFieldToActivePane(core::SortField::Name); return;
        case 26: ApplySortFieldToActivePane(core::SortField::Modified); return;
        case 27: ApplySortFieldToActivePane(core::SortField::Size); return;
        case 28: ApplySortFieldToActivePane(core::SortField::Type); return;
        case 29: ApplyViewScopeToActivePane(core::ViewApplyScope::CurrentAndSubfolders); return;
        case 30: ApplyViewScopeToActivePane(core::ViewApplyScope::GlobalDefault); return;
        default: break;
    }
    Render();
}

void BlinkWindow::HandleGlobalSummonHotkey() {
    if (!hwnd_) return;
    // Check whether ANY Blink window (primary or secondary) is currently in the foreground.
    bool any_blink_front = false;
    if (HWND fg = GetForegroundWindow()) {
        wchar_t cls[64]{};
        if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) > 0 &&
            wcscmp(cls, L"BlinkV2MainWindowClass") == 0) {
            any_blink_front = true;
        }
    }
    if (any_blink_front) {
        SpawnInProcessWindow();
        return;
    }
    WakeWindowToFront();
}

void BlinkWindow::ApplyCustomHomeOrdersLocked() {
    if (!settings_.place_order.empty() && places_.size() > 2) {
        auto rank = [&](const std::wstring& name) -> size_t {
            for (size_t i = 0; i < settings_.place_order.size(); ++i) {
                if (settings_.place_order[i] == name) return i;
            }
            return settings_.place_order.size() + 1000;
        };
        std::stable_sort(places_.begin() + 1, places_.end(),
                         [&](const core::KnownPlace& a, const core::KnownPlace& b) {
                             return rank(a.name) < rank(b.name);
                         });
    }
    if (!settings_.drive_order.empty() && drives_.size() > 1) {
        auto rank = [&](const std::wstring& root) -> size_t {
            for (size_t i = 0; i < settings_.drive_order.size(); ++i) {
                if (_wcsicmp(settings_.drive_order[i].c_str(), root.c_str()) == 0) return i;
            }
            return settings_.drive_order.size() + 1000;
        };
        std::stable_sort(drives_.begin(), drives_.end(),
                         [&](const core::DriveInfo& a, const core::DriveInfo& b) {
                             return rank(a.root) < rank(b.root);
                         });
    }
}

void BlinkWindow::ApplyCustomRemoteOrder() {
    if (settings_.remote_order.empty() || remotes_.size() <= 1) return;
    auto rank = [&](const std::wstring& name) -> size_t {
        for (size_t i = 0; i < settings_.remote_order.size(); ++i) {
            if (settings_.remote_order[i] == name) return i;
        }
        return settings_.remote_order.size() + 1000;
    };
    std::stable_sort(remotes_.begin(), remotes_.end(),
                     [&](const remote::RemoteProfile& a, const remote::RemoteProfile& b) {
                         return rank(a.name) < rank(b.name);
                     });
}

void BlinkWindow::CommitHomeCardReorder(int group, int src_slot, int dst_slot) {
    if (group == 1) {
        std::lock_guard<std::mutex> lock(data_mutex_);
        const int s = src_slot + 1, d = dst_slot + 1;
        if (s >= 1 && d >= 1 && s < static_cast<int>(places_.size()) && d < static_cast<int>(places_.size())) {
            auto item = places_[static_cast<size_t>(s)];
            places_.erase(places_.begin() + s);
            places_.insert(places_.begin() + d, std::move(item));
            settings_.place_order.clear();
            for (size_t i = 1; i < places_.size(); ++i) settings_.place_order.push_back(places_[i].name);
            core::SaveSettings(settings_);
        }
    } else if (group == 2) {
        std::lock_guard<std::mutex> lock(data_mutex_);
        if (src_slot >= 0 && dst_slot >= 0 &&
            src_slot < static_cast<int>(drives_.size()) && dst_slot < static_cast<int>(drives_.size())) {
            auto item = drives_[static_cast<size_t>(src_slot)];
            drives_.erase(drives_.begin() + src_slot);
            drives_.insert(drives_.begin() + dst_slot, std::move(item));
            settings_.drive_order.clear();
            for (const auto& dr : drives_) settings_.drive_order.push_back(dr.root);
            core::SaveSettings(settings_);
        }
    } else if (group == 3) {
        if (src_slot >= 0 && dst_slot >= 0 &&
            src_slot < static_cast<int>(remotes_.size()) && dst_slot < static_cast<int>(remotes_.size())) {
            auto item = remotes_[static_cast<size_t>(src_slot)];
            remotes_.erase(remotes_.begin() + src_slot);
            remotes_.insert(remotes_.begin() + dst_slot, std::move(item));
            settings_.remote_order.clear();
            for (const auto& rp : remotes_) settings_.remote_order.push_back(rp.name);
            remote::SaveRemoteProfiles(remotes_);
            core::SaveSettings(settings_);
        }
    }
}

void BlinkWindow::PromptInstallUpdate(const UpdateCheckResult& info) {
    const auto choice = ShowUpdateAvailableDialog(
        hwnd_, info, settings_.theme, core::ResolvePalette(settings_.theme),
        [this]() { CloseAllBlinkInstances(); });
    if (choice == UpdatePromptChoice::DisableAutoCheck) {
        settings_.auto_check_update = false;
        settings_.ignored_update_version = info.latest_version;
        core::SaveSettings(settings_);
    }
}

void BlinkWindow::CheckForUpdatesAsync(bool manual) {
    HWND target = hwnd_;
    const std::wstring feed = settings_.update_feed_url;
    const core::UpdateChannel pref_ch = settings_.update_channel;
    pool_.Post(core::TaskLane::BackgroundUi, [target, feed, pref_ch, manual]() {
        if (manual) {
            auto* rep = new MultiChannelUpdateReport(CheckAllUpdateChannelsSync(pref_ch, feed, nullptr));
            if (!PostMessageW(target, kMsgMultiUpdateReady, 0, reinterpret_cast<LPARAM>(rep))) {
                delete rep;
            }
        } else {
            Sleep(1800);
            auto* res = new UpdateCheckResult(CheckForUpdateSync(feed, pref_ch));
            if (!PostMessageW(target, kMsgUpdateReady, 0, reinterpret_cast<LPARAM>(res))) {
                delete res;
            }
        }
    });
}

bool BlinkWindow::WriteWorkspaceSnapshotJson(const std::wstring& dst_path) const {
    if (!agent::IsSafeAgentWorkspaceSnapshotPath(dst_path)) return false;

    auto w2u = [](const std::wstring& w) -> std::string {
        if (w.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                          nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                            out.data(), n, nullptr, nullptr);
        return out;
    };

    std::ostringstream s;
    s << "{\"window_running\":true"
      << ",\"window_pid\":" << GetCurrentProcessId()
      << ",\"window_visible\":" << (IsWindowVisible(hwnd_) ? "true" : "false")
      << ",\"version\":\"" << agent::JsonEscape(w2u(kAppVersion)) << "\""
      << ",\"active_tab\":" << active_tab_
      << ",\"tab_count\":" << tabs_.size()
      << ",\"global_search_mode\":" << (global_search_mode_ ? "true" : "false")
      << ",\"show_hidden\":" << (settings_.show_hidden ? "true" : "false")
      << ",\"tabs\":[";

    for (size_t ti = 0; ti < tabs_.size(); ++ti) {
        const auto& tab = tabs_[ti];
        if (ti > 0) s << ",";
        s << "{\"index\":" << ti
          << ",\"active\":" << (static_cast<int>(ti) == active_tab_ ? "true" : "false")
          << ",\"split_mode\":" << (tab.split_mode ? "true" : "false")
          << ",\"active_pane\":" << (tab.split_mode ? tab.active_pane : 0)
          << ",\"panes\":[";
        const int pane_cnt = tab.split_mode ? 2 : 1;
        for (int pi = 0; pi < pane_cnt; ++pi) {
            const auto& pane = tab.panes[pi];
            if (pi > 0) s << ",";
            const bool is_rem = IsPaneRemote(pane);
            std::string mode = "local";
            std::wstring loc = pane.current_path;
            if (is_rem) {
                mode = "remote";
                loc = remote::FormatRemoteLocationUri(remotes_[static_cast<size_t>(pane.remote_idx)], pane.remote_dir);
            } else if (pane.is_search_view) {
                mode = "search";
            } else if (pane.IsRecycleBin()) {
                mode = "recycle_bin";
            } else if (loc.empty()) {
                mode = "home";
            }

            std::vector<std::wstring> sel_items;
            const size_t vis_n = std::min(pane.visible_indices.size(), pane.selected.size());
            for (size_t vi = 0; vi < vis_n && sel_items.size() < 200; ++vi) {
                if (pane.selected[vi]) {
                    std::wstring fp = pane.FullPathAtVisible(static_cast<int>(vi));
                    if (is_rem && !fp.empty() && !remote::IsRemoteLocationUri(fp)) {
                        fp = remote::FormatRemoteLocationUri(remotes_[static_cast<size_t>(pane.remote_idx)], fp);
                    }
                    if (!fp.empty()) sel_items.push_back(std::move(fp));
                }
            }

            s << "{\"pane_index\":" << pi
              << ",\"focused\":" << ((tab.split_mode ? tab.active_pane : 0) == pi ? "true" : "false")
              << ",\"mode\":\"" << mode << "\""
              << ",\"location\":\"" << agent::JsonEscape(w2u(loc)) << "\""
              << ",\"filter\":\"" << agent::JsonEscape(w2u(pane.filter_text)) << "\""
              << ",\"total_entries\":" << pane.entries.size()
              << ",\"visible_entries\":" << pane.visible_indices.size()
              << ",\"selected_count\":" << pane.SelectedCount()
              << ",\"selected_items\":[";
            for (size_t si = 0; si < sel_items.size(); ++si) {
                if (si > 0) s << ",";
                s << "\"" << agent::JsonEscape(w2u(sel_items[si])) << "\"";
            }
            s << "]}";
        }
        s << "]}";
    }
    s << "]}";

    const std::string payload = s.str();
    const std::wstring tmp_path = dst_path + L".tmp";
    {
        std::ofstream fout(tmp_path, std::ios::binary | std::ios::trunc);
        if (!fout) return false;
        fout.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        if (!fout.good()) return false;
    }
    return MoveFileExW(tmp_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

bool BlinkWindow::PromptCreateDesktopShortcutAndRelocate() {
    wchar_t self_exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self_exe, MAX_PATH) == 0) return false;
    std::wstring final_exe(self_exe);
    bool relocated = false;

    const int move_ans = MessageBoxW(
        hwnd_,
        L"是否将 Blink 程序本体移动到其他固定目录存放？\n\n"
        L"• 是：选择存放目录，移动本体为 Blink.exe 并在桌面创建干净的「Blink」快捷方式\n"
        L"• 否：保持本体在当前位置，直接创建桌面快捷方式",
        L"Blink — 桌面快捷方式与存放位置",
        MB_YESNO | MB_ICONQUESTION);
    if (move_ans == IDYES) {
        std::wstring picked_dir;
        if (ShowBlinkFolderPicker(hwnd_, settings_.theme, core::ResolvePalette(settings_.theme),
                                  picked_dir, L"选择 Blink 本体存放目录") &&
            !picked_dir.empty()) {
            const std::wstring dst_exe = core::JoinPath(picked_dir, L"Blink.exe");
            if (_wcsicmp(dst_exe.c_str(), self_exe) != 0) {
                bool copied = CopyFileW(self_exe, dst_exe.c_str(), FALSE) != FALSE;
                if (!copied) {
                    // NTFS allows renaming a running/locked exe aside so we can place the new Blink.exe cleanly!
                    const std::wstring old_aside = dst_exe + L".old";
                    DeleteFileW(old_aside.c_str());
                    if (MoveFileExW(dst_exe.c_str(), old_aside.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                        copied = CopyFileW(self_exe, dst_exe.c_str(), FALSE) != FALSE;
                        if (copied) {
                            MoveFileExW(old_aside.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                        }
                    }
                }
                if (!copied) {
                    // Ask any other lingering Blink instances to exit, then retry once more
                    const UINT exit_msg = GetForceExitAllMsg();
                    struct OtherCtx { HWND self; UINT msg; } octx{hwnd_, exit_msg};
                    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
                        auto* c = reinterpret_cast<OtherCtx*>(lp);
                        if (w == c->self) return TRUE;
                        wchar_t cls[64]{};
                        if (GetClassNameW(w, cls, static_cast<int>(std::size(cls))) > 0 &&
                            wcscmp(cls, L"BlinkV2MainWindowClass") == 0) {
                            PostMessageW(w, c->msg, 0, 0);
                        }
                        return TRUE;
                    }, reinterpret_cast<LPARAM>(&octx));
                    Sleep(450);
                    const std::wstring old_aside = dst_exe + L".old";
                    MoveFileExW(dst_exe.c_str(), old_aside.c_str(), MOVEFILE_REPLACE_EXISTING);
                    copied = CopyFileW(self_exe, dst_exe.c_str(), FALSE) != FALSE;
                    if (copied) {
                        MoveFileExW(old_aside.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
                    }
                }
                if (copied) {
                    final_exe = dst_exe;
                    relocated = true;
                } else {
                    const std::wstring err = L"移动本体失败：目标目录无写入权限或 Blink.exe 被占用";
                    status_toast_ = err;
                    SetSettingsDialogToast(err);
                    Render();
                    return false;
                }
            }
        }
    }

    std::wstring sc_err;
    if (CreateDesktopBlinkShortcut(final_exe, &sc_err)) {
        const std::wstring ok_msg = relocated
            ? (L"已将本体移至 " + final_exe + L" 并创建桌面快捷方式，即将切换启动…")
            : L"已创建桌面快捷方式「Blink」";
        status_toast_ = ok_msg;
        SetSettingsDialogToast(ok_msg);
        Render();
    } else {
        const std::wstring err_msg = sc_err.empty() ? L"创建桌面快捷方式失败" : sc_err;
        status_toast_ = err_msg;
        SetSettingsDialogToast(err_msg);
        Render();
        return false;
    }

    if (relocated) {
        // Migrate active Auto-Start and Default File Manager paths to final_exe BEFORE
        // spawning final_exe with `--cleanup-old` (which deletes self_exe)!
        const bool had_autostart = IsBlinkAutoStartEnabled();
        if (had_autostart) {
            SetBlinkAutoStartForExe(true, final_exe, settings_.prefer_default_fm, nullptr);
        }
        if (settings_.prefer_default_fm || is_default_fm_) {
            SetBlinkDefaultFileManagerForExe(true, final_exe, !had_autostart, nullptr);
        }
        std::wstring cmd = L"\"" + final_exe + L"\" --cleanup-old " +
                           std::to_wstring(GetCurrentProcessId()) + L" \"" + self_exe + L"\"";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(final_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            CloseAllBlinkInstances();
            return true;
        }
    }
    return false;
}

void BlinkWindow::SpawnInProcessWindow() {
    SpawnInProcessWindowWithOptions(StartupOptions{});
}

BlinkWindow* BlinkWindow::SpawnInProcessWindowWithOptions(StartupOptions child_opts) {
    child_opts.is_primary_instance = false;
    child_opts.is_inprocess_child = true;
    child_opts.has_shared_state = true;
    child_opts.shared_settings = settings_;
    child_opts.shared_remotes = remotes_;
    child_opts.shared_share_cfg = share_cfg_;
    child_opts.shared_is_default_fm = is_default_fm_;
    child_opts.shared_wallpaper_bmp = wallpaper_bmp_;
    child_opts.shared_logo_bmp = app_logo_bmp_;
    child_opts.shared_locate_badge_bmp = locate_badge_bmp_;
    {
        std::lock_guard<std::mutex> lk(data_mutex_);
        child_opts.shared_drives = drives_;
        child_opts.shared_places = places_;
    }

    // Instant <10ms fast path: pop pre-warmed spare window from pool!
    if (g_spare_window && g_spare_window->hwnd_ && IsWindow(g_spare_window->hwnd_)) {
        BlinkWindow* child = g_spare_window;
        g_spare_window = nullptr;
        child->ActivateFromSpare(std::move(child_opts));
        if (g_primary_window && g_primary_window->hwnd_) {
            SetTimer(g_primary_window->hwnd_, kSpareWarmTimerId, 500, nullptr);
        }
        return child;
    }

    auto* child = new BlinkWindow(std::move(child_opts));
    if (child->Create(GetModuleHandleW(nullptr), SW_SHOWNORMAL)) {
        if (child->hwnd_) {
            ForceWindowToForeground(child->hwnd_);
        }
        if (g_primary_window && g_primary_window->hwnd_) {
            SetTimer(g_primary_window->hwnd_, kSpareWarmTimerId, 500, nullptr);
        }
        return child;
    }
    delete child;
    return nullptr;
}

void BlinkWindow::PrewarmSpareWindow() {
    if (!opts_.is_primary_instance || opts_.measure_startup || !opts_.bench_dir.empty()) return;
    if (g_spare_window && g_spare_window->hwnd_ && IsWindow(g_spare_window->hwnd_)) return;
    StartupOptions sp;
    sp.is_primary_instance = false;
    sp.is_inprocess_child = true;
    sp.start_minimized = true;
    sp.start_as_spare = true;
    sp.has_shared_state = true;
    sp.shared_settings = settings_;
    sp.shared_remotes = remotes_;
    sp.shared_share_cfg = share_cfg_;
    sp.shared_is_default_fm = is_default_fm_;
    sp.shared_wallpaper_bmp = wallpaper_bmp_;
    sp.shared_logo_bmp = app_logo_bmp_;
    sp.shared_locate_badge_bmp = locate_badge_bmp_;
    {
        std::lock_guard<std::mutex> lk(data_mutex_);
        sp.shared_drives = drives_;
        sp.shared_places = places_;
    }
    auto* child = new BlinkWindow(std::move(sp));
    if (child->Create(GetModuleHandleW(nullptr), SW_HIDE)) {
        g_spare_window = child;
    } else {
        delete child;
    }
}

void BlinkWindow::ActivateFromSpare(StartupOptions child_opts) {
    is_spare_ = false;
    opts_.start_minimized = false;
    opts_.start_as_spare = false;
    opts_.start_qpc = 0;
    core::EnsureValidQpcTiming(opts_.start_qpc, opts_.qpc_freq);
    last_tick_qpc_ = opts_.start_qpc;
    first_frame_recorded_ = false;
    settings_ = child_opts.shared_settings;
    remotes_ = child_opts.shared_remotes;
    share_cfg_ = child_opts.shared_share_cfg;
    is_default_fm_ = child_opts.shared_is_default_fm;
    wallpaper_bmp_ = child_opts.shared_wallpaper_bmp;
    app_logo_bmp_ = child_opts.shared_logo_bmp;
    locate_badge_bmp_ = child_opts.shared_locate_badge_bmp;
    {
        std::lock_guard<std::mutex> lk(data_mutex_);
        drives_ = child_opts.shared_drives;
        places_ = child_opts.shared_places;
    }
    RefreshTheme(false);
    int win_x = CW_USEDEFAULT;
    int win_y = CW_USEDEFAULT;
    if (child_opts.has_initial_pos) {
        win_x = child_opts.initial_x;
        win_y = child_opts.initial_y;
        POINT pt{win_x + 160, win_y + 20};
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi)) {
            win_x = std::clamp(win_x, static_cast<int>(mi.rcWork.left) - 400, static_cast<int>(mi.rcWork.right) - 200);
            win_y = std::clamp(win_y, static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom) - 120);
        }
    } else if (HWND fg = GetForegroundWindow()) {
        RECT fr{};
        if (GetWindowRect(fg, &fr)) {
            win_x = fr.left + 28;
            win_y = fr.top + 28;
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) {
                if (win_x + 400 > mi.rcWork.right || win_y + 300 > mi.rcWork.bottom) {
                    win_x = mi.rcWork.left + 64;
                    win_y = mi.rcWork.top + 48;
                }
            }
        }
    }
    if (win_x != CW_USEDEFAULT && win_y != CW_USEDEFAULT) {
        SetWindowPos(hwnd_, nullptr, win_x, win_y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (!tabs_.empty()) {
        tabs_[0].panes[0].view_mode = child_opts.has_initial_view_mode ? child_opts.initial_view_mode : settings_.default_view;
        tabs_[0].panes[1].view_mode = settings_.default_view;
        tabs_[0].panes[0].group_by = settings_.group_by;
        tabs_[0].panes[1].group_by = settings_.group_by;
    }
    if (!child_opts.initial_select.empty()) {
        std::wstring parent_dir, leaf_name;
        if (core::SplitRevealTarget(child_opts.initial_select, parent_dir, leaf_name) && !leaf_name.empty()) {
            RevealTargetsInPane(0, 0, parent_dir, {leaf_name}, true);
        } else {
            NavigatePane(0, 0, parent_dir.empty() ? child_opts.initial_select : parent_dir, true);
        }
    } else if (child_opts.initial_remote_idx >= 0 && child_opts.initial_remote_idx < static_cast<int>(remotes_.size())) {
        BrowseRemoteProfileInPane(0, 0, child_opts.initial_remote_idx, child_opts.initial_remote_dir, true);
    } else if (!child_opts.initial_path.empty()) {
        NavigatePane(0, 0, child_opts.initial_path, true);
    }
    if (child_opts.has_initial_view_mode && !tabs_.empty()) {
        tabs_[0].panes[0].view_mode = child_opts.initial_view_mode;
    }
    Render();
    ShowWindow(hwnd_, SW_SHOWNORMAL);
    ForceWindowToForeground(hwnd_);
    SyncShellSelectFolder(true);
    PostMessageW(hwnd_, kMsgPostInit, 0, 0);
}

static LRESULT CALLBACK TabGhostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const bool is_dark = (GetWindowLongPtrW(hwnd, GWLP_USERDATA) & 1) != 0;
        const bool merge_ok = (GetWindowLongPtrW(hwnd, GWLP_USERDATA) & 2) != 0;
        HBRUSH bg = CreateSolidBrush(is_dark ? RGB(34, 38, 48) : RGB(246, 249, 255));
        HPEN pen = CreatePen(PS_SOLID, 2, merge_ok ? RGB(45, 200, 130) : RGB(74, 158, 255));
        HGDIOBJ ob = SelectObject(hdc, bg);
        HGDIOBJ op = SelectObject(hdc, pen);
        RoundRect(hdc, rc.left + 1, rc.top + 1, rc.right - 1, rc.bottom - 1, 14, 14);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(bg);
        DeleteObject(pen);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, is_dark ? RGB(242, 245, 252) : RGB(22, 26, 36));
        HFONT f = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ of = SelectObject(hdc, f);
        wchar_t text[256]{};
        GetWindowTextW(hwnd, text, 255);
        RECT tr = rc;
        tr.left += 14;
        tr.right -= 12;
        DrawTextW(hdc, text, -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, of);
        DeleteObject(f);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void BlinkWindow::ShowOrUpdateTabGhost(POINT screen_pt, const std::wstring& title, bool merge_ready) {
    static bool ghost_cls_reg = false;
    if (!ghost_cls_reg) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = TabGhostWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"BlinkTabGhostPill";
        RegisterClassExW(&wc);
        ghost_cls_reg = true;
    }
    const int gw = 248;
    const int gh = 40;
    const std::wstring label = (merge_ready ? L"⇢ 合并：" : L"↗ 独立窗口：") + title;
    if (!tab_ghost_hwnd_) {
        tab_ghost_hwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
            L"BlinkTabGhostPill", label.c_str(), WS_POPUP,
            screen_pt.x - 110, screen_pt.y - 20, gw, gh,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (tab_ghost_hwnd_) {
            SetLayeredWindowAttributes(tab_ghost_hwnd_, 0, 232, LWA_ALPHA);
            HRGN rgn = CreateRoundRectRgn(0, 0, gw + 1, gh + 1, 14, 14);
            SetWindowRgn(tab_ghost_hwnd_, rgn, TRUE);
        }
    }
    if (tab_ghost_hwnd_) {
        const LONG_PTR flags = (palette_.is_dark ? 1 : 0) | (merge_ready ? 2 : 0);
        const bool changed = (label != tab_ghost_title_) || (merge_ready != tab_ghost_merge_ready_);
        if (changed) {
            tab_ghost_title_ = label;
            tab_ghost_merge_ready_ = merge_ready;
            SetWindowLongPtrW(tab_ghost_hwnd_, GWLP_USERDATA, flags);
            SetWindowTextW(tab_ghost_hwnd_, label.c_str());
            InvalidateRect(tab_ghost_hwnd_, nullptr, TRUE);
        }
        SetWindowPos(tab_ghost_hwnd_, HWND_TOPMOST, screen_pt.x - 110, screen_pt.y - 20, gw, gh,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        tab_ghost_active_ = true;
    }
}

void BlinkWindow::HideTabGhost() {
    tab_ghost_active_ = false;
    tab_ghost_title_.clear();
    tab_ghost_merge_ready_ = false;
    if (tab_ghost_hwnd_) {
        DestroyWindow(tab_ghost_hwnd_);
        tab_ghost_hwnd_ = nullptr;
    }
}

void BlinkWindow::DrainPendingExternalRequests() {
    std::vector<PendingExternalRequest> reqs;
    {
        std::lock_guard<std::mutex> lk(data_mutex_);
        reqs.swap(pending_ext_reqs_);
    }
    if (is_spare_ && g_primary_window && g_primary_window != this) {
        {
            std::lock_guard<std::mutex> lk(g_primary_window->data_mutex_);
            for (auto& r : reqs) g_primary_window->pending_ext_reqs_.push_back(std::move(r));
        }
        if (g_primary_window->hwnd_) PostMessageW(g_primary_window->hwnd_, kMsgExternalOpen, 0, 0);
        return;
    }
    for (const auto& r : reqs) {
        if (r.kind == 0x424C4B32u) {
            ExpandFromQuickSearch(r.arg);
            ForceWindowToForeground(hwnd_);
        } else if (r.kind == 0x424C4B33u) {
            std::wstring p_dir, p_leaf;
            core::SplitRevealTarget(r.arg, p_dir, p_leaf);
            const auto& cur_pane = tabs_[static_cast<size_t>(active_tab_)].Active();
            const bool same_visible_dir = IsWindowVisible(hwnd_) &&
                                          !cur_pane.IsRemote() && !cur_pane.is_search_view &&
                                          !p_dir.empty() &&
                                          core::ToLowerFast(cur_pane.current_path) == core::ToLowerFast(p_dir);
            if (!IsWindowVisible(hwnd_) || same_visible_dir) {
                RevealTargetInBlink(r.arg);
                ForceWindowToForeground(hwnd_);
            } else {
                StartupOptions copts;
                copts.initial_select = r.arg;
                SpawnInProcessWindowWithOptions(std::move(copts));
            }
        } else if (r.kind == 0x424C4B31u) {
            std::wstring open_path = r.arg;
            std::wstring select_path;
            if (!open_path.empty() && !core::IsPotentiallySlowOrVirtualPath(open_path) && !remote::IsPathOnMountedRemoteDrive(open_path)) {
                const DWORD fattr = GetFileAttributesW(open_path.c_str());
                if (fattr != INVALID_FILE_ATTRIBUTES && !(fattr & FILE_ATTRIBUTE_DIRECTORY)) {
                    select_path = open_path;
                    open_path.clear();
                }
            }
            const auto& cur_pane = tabs_[static_cast<size_t>(active_tab_)].Active();
            const bool same_visible_open =
                IsWindowVisible(hwnd_) && select_path.empty() && !open_path.empty() &&
                !cur_pane.IsRemote() && !cur_pane.is_search_view &&
                core::ToLowerFast(core::ExpandLocalShortPath(cur_pane.current_path)) ==
                    core::ToLowerFast(core::ExpandLocalShortPath(open_path));

            if (!IsWindowVisible(hwnd_)) {
                if (!select_path.empty()) {
                    opts_.start_minimized = false;
                    RevealTargetInBlink(select_path);
                    if (opts_.is_primary_instance && !opts_.measure_startup && opts_.bench_dir.empty() && !g_spare_window) {
                        SetTimer(hwnd_, kSpareWarmTimerId, 400, nullptr);
                    }
                } else {
                    tabs_[static_cast<size_t>(active_tab_)].active_pane = 0;
                    NavigatePane(active_tab_, 0, open_path, true);
                    WakeWindowToFront();
                }
                ForceWindowToForeground(hwnd_);
            } else if (same_visible_open) {
                if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
                ForceWindowToForeground(hwnd_);
                SyncShellSelectFolder(true);
            } else {
                StartupOptions copts;
                copts.initial_path = open_path;
                copts.initial_select = select_path;
                SpawnInProcessWindowWithOptions(std::move(copts));
            }
        }
    }
}

void BlinkWindow::RunPostFirstFrameInit() {
    if (!opts_.is_inprocess_child || drives_.empty()) {
        QueryDrivesAsync();
    }
    LoadIndexAsync();
    if (opts_.measure_startup || !opts_.is_primary_instance) return;
    if (!opts_.start_minimized || IsWindowVisible(hwnd_)) {
        SetTimer(hwnd_, kSpareWarmTimerId, 400, nullptr);
    }
    if (share_cfg_.enabled) {
        const auto cfg_copy = share_cfg_;
        pool_.Post(core::TaskLane::BackgroundUi, [cfg_copy]() {
            remote::StartOrUpdateShareServer(cfg_copy);
        });
    }
    if (share_cfg_.clipboard_sync_enabled) {
        SyncClipboardService();
    }
    shell_menu_bridge_.Prewarm();
    const std::wstring rcache_dir = core::ResolveRemoteFileCacheDir(settings_);
    const int rcache_days = std::clamp(settings_.remote_cache_days, 1, 7);
    pool_.Post(core::TaskLane::BackgroundUi, [rcache_dir, rcache_days]() {
        PruneStaleRemoteDragStagingDirs();
        ops::PruneStaleRecycleDragDirs();
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((rcache_dir + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        FILETIME now_ft{};
        GetSystemTimeAsFileTime(&now_ft);
        const uint64_t now_100ns = (static_cast<uint64_t>(now_ft.dwHighDateTime) << 32) | now_ft.dwLowDateTime;
        const uint64_t max_age = static_cast<uint64_t>(rcache_days) * 86400ULL * 10000000ULL;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring entry_p = rcache_dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                WIN32_FIND_DATAW sfd{};
                HANDLE sh = FindFirstFileW((entry_p + L"\\*").c_str(), &sfd);
                if (sh != INVALID_HANDLE_VALUE) {
                    do {
                        if (sfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                        const std::wstring sfp = entry_p + L"\\" + sfd.cFileName;
                        const uint64_t sf_100ns = (static_cast<uint64_t>(sfd.ftLastWriteTime.dwHighDateTime) << 32) |
                                                  sfd.ftLastWriteTime.dwLowDateTime;
                        if (now_100ns > sf_100ns && (now_100ns - sf_100ns) > max_age &&
                            !remote::IsActivelyWatchedRemoteEditFile(sfp)) {
                            DeleteFileW(sfp.c_str());
                        }
                    } while (FindNextFileW(sh, &sfd));
                    FindClose(sh);
                }
                RemoveDirectoryW(entry_p.c_str());
                continue;
            }
            const uint64_t f_100ns = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
            if (now_100ns > f_100ns && (now_100ns - f_100ns) > max_age &&
                !remote::IsActivelyWatchedRemoteEditFile(entry_p)) {
                DeleteFileW(entry_p.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    });
    if (!settings_.auto_mount_remotes.empty() && remote::IsWinFspAvailable()) {
        const auto saved_mounts = settings_.auto_mount_remotes;
        const auto saved_remotes = remotes_;
        pool_.Post(core::TaskLane::BackgroundUi, [this, saved_mounts, saved_remotes]() {
            bool any_ok = false;
            for (const auto& [pname, pref_drv] : saved_mounts) {
                for (const auto& prof : saved_remotes) {
                    if (prof.name == pname &&
                        (prof.protocol == remote::RemoteProtocol::WebDav ||
                         prof.protocol == remote::RemoteProtocol::Sftp)) {
                        std::wstring actual_drv;
                        if (remote::MountRemoteDrive(prof, actual_drv, nullptr, pref_drv)) {
                            any_ok = true;
                        }
                        break;
                    }
                }
            }
            if (any_ok) QueryDrivesAsync();
        });
    }
}

void BlinkWindow::CloseTabAt(int tab_idx, bool record_history) {
    if (tabs_.size() <= 1 || tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    if (record_history) {
        const auto& p = tabs_[static_cast<size_t>(tab_idx)].Active();
        ClosedTabEntry entry;
        entry.path = p.current_path;
        entry.remote_idx = IsPaneRemote(p) ? p.remote_idx : -1;
        entry.remote_dir = p.remote_dir;
        entry.view_mode = p.view_mode;
        closed_tabs_.push_back(std::move(entry));
        if (closed_tabs_.size() > 15) closed_tabs_.erase(closed_tabs_.begin());
    }
    tabs_.erase(tabs_.begin() + tab_idx);
    if (active_tab_ >= static_cast<int>(tabs_.size())) {
        active_tab_ = static_cast<int>(tabs_.size()) - 1;
    } else if (tab_idx < active_tab_) {
        --active_tab_;
    }
    SyncPaneWatchers();
    KickAnimation();
    Render();
}

void BlinkWindow::DuplicateTabAt(int tab_idx) {
    if (tabs_.size() >= 10 || tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    const auto& src = tabs_[static_cast<size_t>(tab_idx)].Active();
    const std::wstring src_path = src.current_path;
    const bool is_rem = IsPaneRemote(src);
    const int ridx = src.remote_idx;
    const std::wstring rdir = src.remote_dir;
    const auto vm = src.view_mode;
    TabWorkspace nw;
    nw.panes[0].view_mode = vm;
    nw.panes[1].view_mode = settings_.default_view;
    nw.panes[0].group_by = src.group_by;
    nw.panes[1].group_by = settings_.group_by;
    const int insert_pos = tab_idx + 1;
    tabs_.insert(tabs_.begin() + insert_pos, std::move(nw));
    active_tab_ = insert_pos;
    if (is_rem) {
        BrowseRemoteProfileInPane(active_tab_, 0, ridx, rdir, true);
    } else {
        NavigatePane(active_tab_, 0, src_path, true);
    }
    SyncPaneWatchers();
    KickAnimation();
    Render();
}

void BlinkWindow::ReopenLastClosedTab() {
    if (closed_tabs_.empty() || tabs_.size() >= 10) return;
    ClosedTabEntry entry = std::move(closed_tabs_.back());
    closed_tabs_.pop_back();
    TabWorkspace nw;
    nw.panes[0].view_mode = entry.view_mode;
    nw.panes[1].view_mode = settings_.default_view;
    nw.panes[0].group_by = settings_.group_by;
    nw.panes[1].group_by = settings_.group_by;
    tabs_.push_back(std::move(nw));
    active_tab_ = static_cast<int>(tabs_.size()) - 1;
    if (entry.remote_idx >= 0 && entry.remote_idx < static_cast<int>(remotes_.size())) {
        BrowseRemoteProfileInPane(active_tab_, 0, entry.remote_idx, entry.remote_dir, true);
    } else {
        NavigatePane(active_tab_, 0, entry.path, true);
    }
    SyncPaneWatchers();
    KickAnimation();
    Render();
}

void BlinkWindow::DetachTabToNewWindow(int tab_idx, POINT screen_pt, bool begin_drag_move) {
    if (tabs_.size() <= 1 || tab_idx < 0 || tab_idx >= static_cast<int>(tabs_.size())) return;
    const auto& src = tabs_[static_cast<size_t>(tab_idx)].Active();
    StartupOptions copts;
    copts.has_initial_view_mode = true;
    copts.initial_view_mode = src.view_mode;
    if (IsPaneRemote(src)) {
        copts.initial_remote_idx = src.remote_idx;
        copts.initial_remote_dir = src.remote_dir;
    } else {
        copts.initial_path = src.current_path;
    }
    copts.has_initial_pos = true;
    copts.initial_x = screen_pt.x - 160;
    copts.initial_y = screen_pt.y - 18;
    CloseTabAt(tab_idx, false);
    BlinkWindow* child = SpawnInProcessWindowWithOptions(std::move(copts));
    if (child && child->hwnd_ && begin_drag_move && (GetKeyState(VK_LBUTTON) & 0x8000)) {
        SendMessageW(child->hwnd_, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(screen_pt.x, screen_pt.y));
    }
}

static HWND FindMergeTargetBlinkWindow(HWND self, POINT pt) {
    struct EnumCtx { HWND self; POINT pt; HWND target; };
    EnumCtx ctx{self, pt, nullptr};
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<EnumCtx*>(lp);
        if (hw == c->self || !IsWindowVisible(hw) || IsIconic(hw)) return TRUE;
        wchar_t cls[64]{};
        if (GetClassNameW(hw, cls, 64) == 0) return TRUE;
        if (wcscmp(cls, L"BlinkV2MainWindowClass") != 0) return TRUE;
        RECT wr{};
        if (!GetWindowRect(hw, &wr)) return TRUE;
        const float dpi_sc = static_cast<float>(GetDpiForWindow(hw)) / 96.0f;
        const int strip_h = static_cast<int>((40.0f + 48.0f) * dpi_sc);
        if (c->pt.x >= wr.left && c->pt.x <= wr.right &&
            c->pt.y >= wr.top - 16 && c->pt.y <= wr.top + strip_h) {
            c->target = hw;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.target;
}

void BlinkWindow::UpdateTabMergeHintDuringMove() {
    if (tabs_.size() != 1 || !hwnd_) return;
    POINT pt{};
    GetCursorPos(&pt);
    const bool over_target = (FindMergeTargetBlinkWindow(hwnd_, pt) != nullptr);
    if (over_target != merge_hint_active_) {
        merge_hint_active_ = over_target;
        status_toast_ = over_target ? L"松开鼠标即可合并到目标窗口标签栏" : L"";
        Render();
    }
}

void BlinkWindow::TryMergeIntoOtherBlinkWindow() {
    if (tabs_.size() != 1 || !hwnd_) return;
    POINT pt{};
    GetCursorPos(&pt);
    HWND target = FindMergeTargetBlinkWindow(hwnd_, pt);
    if (!target) return;
    const auto& p = tabs_[0].Active();
    std::wstring payload = IsPaneRemote(p)
        ? (L"R|" + std::to_wstring(p.remote_idx) + L"|" + p.remote_dir)
        : (L"L|" + p.current_path);
    COPYDATASTRUCT cds{};
    cds.dwData = 0x424C4B34u;
    cds.cbData = static_cast<DWORD>((payload.size() + 1) * sizeof(wchar_t));
    cds.lpData = const_cast<wchar_t*>(payload.c_str());
    DWORD_PTR res = 0;
    if (SendMessageTimeoutW(target, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                            SMTO_ABORTIFHUNG, 1500, &res) && res == TRUE) {
        ForceWindowToForeground(target);
        if (opts_.is_primary_instance) {
            ShowWindow(hwnd_, SW_HIDE);
        } else {
            PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        }
    }
}

} // namespace blink::app
