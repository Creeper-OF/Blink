#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/Settings.h"
#include "Blink/Core/Theme.h"
#include "Blink/Core/ThreadPool.h"
#include "Blink/QuickSearch/QuickSearchBar.h"
#include "Blink/UI/DCompHost.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace {

constexpr UINT kMsgTray = WM_APP + 10;
constexpr UINT kMsgIndexLoaded = WM_APP + 11;
constexpr int kHotkeyId = 9001;

constexpr UINT kTrayShow = 6001;
constexpr UINT kTrayRebuildIdx = 6002;
constexpr UINT kTrayOpenBlink = 6003;
constexpr UINT kTrayExit = 6004;

struct StandaloneApp {
    HINSTANCE instance = nullptr;
    HWND host_hwnd = nullptr;
    NOTIFYICONDATAW nid{};
    bool tray_added = false;

    blink::core::AppSettings settings;
    blink::core::ThemePalette palette;
    blink::core::BlkIndex file_index;
    blink::core::ThreadPool pool{4};
    blink::quicksearch::QuickSearchBar bar;
    std::atomic<bool> building_index{false};
};

std::wstring DefaultIndexPath() {
    wchar_t local[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local))) {
        const std::wstring dir = blink::core::JoinPath(local, L"BlinkV2");
        CreateDirectoryW(dir.c_str(), nullptr);
        return blink::core::JoinPath(dir, L"index.blk6");
    }
    return L"index.blk6";
}

void StartLoadOrBuildIndex(StandaloneApp* app, bool force_rebuild) {
    if (app->building_index.exchange(true)) return;
    HWND target = app->host_hwnd;
    const std::wstring idx_path = DefaultIndexPath();

    std::thread([app, target, idx_path, force_rebuild]() {
        if (!force_rebuild && GetFileAttributesW(idx_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            app->file_index.Open(idx_path);
        }
        if (force_rebuild || !app->file_index.IsOpen()) {
            app->file_index.Close();
            std::vector<std::wstring> roots;
            const DWORD mask = GetLogicalDrives();
            for (int i = 0; i < 26; ++i) {
                if (!(mask & (1u << i))) continue;
                wchar_t r[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', 0};
                if (GetDriveTypeW(r) == DRIVE_FIXED) roots.push_back(r);
            }
            if (!roots.empty()) {
                blink::core::BuildBlkIndex(roots, idx_path, &app->pool, true);
                app->file_index.Open(idx_path);
            }
        }
        app->building_index.store(false);
        if (target && IsWindow(target)) {
            PostMessageW(target, kMsgIndexLoaded, 0, 0);
        }
    }).detach();
}

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<StandaloneApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        app = static_cast<StandaloneApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->host_hwnd = hwnd;
        return TRUE;
    }
    if (!app) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_HOTKEY:
            if (static_cast<int>(wp) == kHotkeyId) {
                app->bar.Toggle();
            }
            return 0;
        case kMsgIndexLoaded:
            return 0;
        case kMsgTray:
            if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
                app->bar.Toggle();
            } else if (lp == WM_RBUTTONUP) {
                POINT pt{};
                GetCursorPos(&pt);
                HMENU menu = CreatePopupMenu();
                if (menu) {
                    AppendMenuW(menu, MF_STRING, kTrayShow, L"呼出 Blink 瞬搜 (Alt+Space)");
                    AppendMenuW(menu, MF_STRING, kTrayRebuildIdx, L"重建全盘文件索引");
                    const std::wstring blink_exe = blink::quicksearch::FindInstalledBlinkExe();
                    if (!blink_exe.empty()) {
                        AppendMenuW(menu, MF_STRING, kTrayOpenBlink, L"打开 Blink 文件管理器");
                    }
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kTrayExit, L"退出 Blink 瞬搜");
                    SetForegroundWindow(hwnd);
                    const UINT cmd = static_cast<UINT>(
                        TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd, nullptr));
                    DestroyMenu(menu);
                    if (cmd == kTrayShow) {
                        app->bar.Show();
                    } else if (cmd == kTrayRebuildIdx) {
                        StartLoadOrBuildIndex(app, true);
                    } else if (cmd == kTrayOpenBlink && !blink_exe.empty()) {
                        ShellExecuteW(nullptr, L"open", blink_exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    } else if (cmd == kTrayExit) {
                        PostQuitMessage(0);
                    }
                }
            }
            return 0;
        case WM_DESTROY:
            UnregisterHotKey(hwnd, kHotkeyId);
            if (app->tray_added) {
                Shell_NotifyIconW(NIM_DELETE, &app->nid);
                app->tray_added = false;
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\BlinkQuickSearchStandaloneMutex");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(L"BlinkQuickSearchStandaloneHost", nullptr)) {
            PostMessageW(existing, WM_HOTKEY, kHotkeyId, 0);
        }
        CloseHandle(mutex);
        return 0;
    }

    OleInitialize(nullptr);

    auto app = std::make_unique<StandaloneApp>();
    app->instance = instance;
    app->settings = blink::core::LoadSettings();
    app->palette = blink::core::ResolvePalette(app->settings.theme);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &HostWndProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"BlinkQuickSearchStandaloneHost";
    RegisterClassExW(&wc);

    HWND host = CreateWindowExW(
        0, wc.lpszClassName, L"Blink 瞬搜",
        0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, instance, app.get());
    if (!host) {
        OleUninitialize();
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    // Tray icon
    app->nid.cbSize = sizeof(app->nid);
    app->nid.hWnd = host;
    app->nid.uID = 1;
    app->nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    app->nid.uCallbackMessage = kMsgTray;
    app->nid.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    if (!app->nid.hIcon) app->nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(app->nid.szTip, L"Blink 瞬搜 (Alt+Space)");
    app->tray_added = Shell_NotifyIconW(NIM_ADD, &app->nid) != FALSE;

    // Register global hotkey (default Alt+Space, fallback Alt+Shift+Space)
    if (!RegisterHotKey(host, kHotkeyId, MOD_ALT | MOD_NOREPEAT, VK_SPACE)) {
        RegisterHotKey(host, kHotkeyId, MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_SPACE);
    }

    blink::quicksearch::QuickSearchCallbacks cbs;
    cbs.get_file_index = [p = app.get()]() -> const blink::core::BlkIndex* {
        return p->file_index.IsOpen() ? &p->file_index : nullptr;
    };
    cbs.on_expand_to_blink = [](const std::wstring& query) {
        const std::wstring blink_exe = blink::quicksearch::FindInstalledBlinkExe();
        if (!blink_exe.empty()) {
            const std::wstring params = query.empty()
                ? std::wstring{}
                : (L"--search \"" + query + L"\"");
            ShellExecuteW(nullptr, L"open", blink_exe.c_str(),
                          params.empty() ? nullptr : params.c_str(), nullptr, SW_SHOWNORMAL);
        } else {
            ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);
        }
    };
    cbs.on_open_in_folder = [](const std::wstring& target_path) {
        blink::quicksearch::RevealInFileManagerFallback(target_path);
    };

    if (!app->bar.Initialize(instance, app->settings.theme, app->palette, std::move(cbs))) {
        DestroyWindow(host);
        blink::ui::ReleaseSharedDCompDevices();
        OleUninitialize();
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    StartLoadOrBuildIndex(app.get(), false);

    // Show immediately on first launch so user sees it right away
    app->bar.Show();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    app->bar.Shutdown();
    DestroyWindow(host);
    app.reset();
    blink::ui::ReleaseSharedDCompDevices();
    OleUninitialize();
    if (mutex) CloseHandle(mutex);
    return 0;
}
