#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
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
constexpr UINT kTrayCustomHotkey = 6002;
constexpr UINT kTrayAutoStart = 6003;
constexpr UINT kTrayRebuildIdx = 6004;
constexpr UINT kTrayOpenBlink = 6005;
constexpr UINT kTrayExit = 6006;

constexpr const wchar_t* kRunRegSubKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunValueName = L"BlinkRay";

struct StandaloneApp {
    HINSTANCE instance = nullptr;
    HWND host_hwnd = nullptr;
    NOTIFYICONDATAW nid{};
    bool tray_added = false;
    bool hotkey_registered = false;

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

bool IsAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    const bool exists = (RegQueryValueExW(hKey, kRunValueName, nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS) &&
                        (type == REG_SZ || type == REG_EXPAND_SZ) && bytes > sizeof(wchar_t);
    RegCloseKey(hKey);
    return exists;
}

bool SetAutoStartEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegSubKey, 0, KEY_WRITE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    bool ok = false;
    if (enable) {
        wchar_t self[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, self, MAX_PATH) > 0) {
            const std::wstring cmd = L"\"" + std::wstring(self) + L"\"";
            ok = (RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                                 reinterpret_cast<const BYTE*>(cmd.c_str()),
                                 static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS);
        }
    } else {
        const LSTATUS st = RegDeleteValueW(hKey, kRunValueName);
        ok = (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(hKey);
    return ok;
}

void UpdateTrayTooltip(StandaloneApp* app) {
    if (!app || !app->tray_added) return;
    const std::wstring tip = L"Blink Ray (" + blink::core::FormatShortcutText(app->settings.quick_search_hotkey) + L")";
    wcsncpy_s(app->nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &app->nid);
}

bool RegisterConfiguredHotkey(StandaloneApp* app) {
    if (!app || !app->host_hwnd) return false;
    if (app->hotkey_registered) {
        UnregisterHotKey(app->host_hwnd, kHotkeyId);
        app->hotkey_registered = false;
    }
    const auto& hk = app->settings.quick_search_hotkey;
    if (hk.vk == 0) return false;
    UINT mods = MOD_NOREPEAT;
    if (hk.ctrl) mods |= MOD_CONTROL;
    if (hk.shift) mods |= MOD_SHIFT;
    if (hk.alt) mods |= MOD_ALT;
    if (mods == MOD_NOREPEAT) return false;
    if (RegisterHotKey(app->host_hwnd, kHotkeyId, mods, hk.vk)) {
        app->hotkey_registered = true;
        UpdateTrayTooltip(app);
        return true;
    }
    return false;
}

// Lightweight modal hotkey recorder dialog for standalone BlinkSearch tray menu.
struct HotkeyCaptureState {
    blink::core::ShortcutBinding result{};
    bool accepted = false;
    bool done = false;
    std::wstring prompt;
};

LRESULT CALLBACK HotkeyCaptureWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<HotkeyCaptureState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = static_cast<HotkeyCaptureState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_SYSKEYDOWN:
        case WM_KEYDOWN: {
            if (wp == VK_ESCAPE) {
                st->accepted = false;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (wp == VK_CONTROL || wp == VK_SHIFT || wp == VK_MENU ||
                wp == VK_LCONTROL || wp == VK_RCONTROL || wp == VK_LSHIFT || wp == VK_RSHIFT ||
                wp == VK_LMENU || wp == VK_RMENU || wp == VK_LWIN || wp == VK_RWIN) {
                return 0;
            }
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
            if (!ctrl && !shift && !alt) {
                st->prompt = L"请至少包含 Ctrl / Alt / Shift 之一（Esc 取消）";
                InvalidateRect(hwnd, nullptr, TRUE);
                return 0;
            }
            st->result = {static_cast<uint32_t>(wp), ctrl, shift, alt};
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            HBRUSH bg = CreateSolidBrush(RGB(28, 31, 38));
            FillRect(hdc, &rc, bg);
            DeleteObject(bg);

            SetBkMode(hdc, TRANSPARENT);
            HFONT f_title = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            HFONT f_sub = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

            HGDIOBJ old_f = SelectObject(hdc, f_title);
            SetTextColor(hdc, RGB(242, 245, 250));
            RECT r1{20, 22, rc.right - 20, 52};
            DrawTextW(hdc, L"按下新的全局瞬搜快捷键", -1, &r1, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            SelectObject(hdc, f_sub);
            SetTextColor(hdc, RGB(152, 178, 220));
            RECT r2{20, 62, rc.right - 20, 102};
            DrawTextW(hdc, st->prompt.c_str(), -1, &r2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            SelectObject(hdc, old_f);
            DeleteObject(f_title);
            DeleteObject(f_sub);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CLOSE:
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool ShowCustomHotkeyDialog(HINSTANCE inst, const blink::core::ShortcutBinding& current,
                            blink::core::ShortcutBinding& out_binding) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &HotkeyCaptureWndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"BlinkSearchHotkeyCaptureClass";
    RegisterClassExW(&wc);

    HotkeyCaptureState st;
    st.prompt = L"当前：" + blink::core::FormatShortcutText(current) + L"  （按 Esc 取消）";

    const int w = 380, h = 136;
    const int sx = GetSystemMetrics(SM_CXSCREEN);
    const int sy = GetSystemMetrics(SM_CYSCREEN);
    HWND dlg = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        wc.lpszClassName,
        L"Blink Ray — 自定义快捷键",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        (sx - w) / 2, (sy - h) / 2, w, h,
        nullptr, nullptr, inst, &st);
    if (!dlg) return false;

    const BOOL dark = TRUE;
    DwmSetWindowAttribute(dlg, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    SetFocus(dlg);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (st.accepted) {
        out_binding = st.result;
        return true;
    }
    return false;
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
                    const std::wstring show_lbl = L"呼出 Blink Ray (" +
                        blink::core::FormatShortcutText(app->settings.quick_search_hotkey) + L")";
                    AppendMenuW(menu, MF_STRING, kTrayShow, show_lbl.c_str());
                    AppendMenuW(menu, MF_STRING, kTrayCustomHotkey, L"自定义快捷键…");
                    const bool auto_start = IsAutoStartEnabled();
                    AppendMenuW(menu, MF_STRING | (auto_start ? MF_CHECKED : MF_UNCHECKED),
                                kTrayAutoStart, L"开机自启");
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kTrayRebuildIdx, L"重建全盘文件索引");
                    const std::wstring blink_exe = blink::quicksearch::FindInstalledBlinkExe();
                    if (!blink_exe.empty()) {
                        AppendMenuW(menu, MF_STRING, kTrayOpenBlink, L"打开 Blink 文件管理器");
                    }
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kTrayExit, L"退出 Blink Ray");
                    SetForegroundWindow(hwnd);
                    const UINT cmd = static_cast<UINT>(
                        TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd, nullptr));
                    DestroyMenu(menu);
                    if (cmd == kTrayShow) {
                        app->bar.Show();
                    } else if (cmd == kTrayCustomHotkey) {
                        blink::core::ShortcutBinding nb{};
                        if (ShowCustomHotkeyDialog(app->instance, app->settings.quick_search_hotkey, nb)) {
                            const auto prev = app->settings.quick_search_hotkey;
                            app->settings.quick_search_hotkey = nb;
                            app->settings.quick_search_enabled = true;
                            if (RegisterConfiguredHotkey(app)) {
                                blink::core::SaveSettings(app->settings);
                            } else {
                                app->settings.quick_search_hotkey = prev;
                                RegisterConfiguredHotkey(app);
                                MessageBoxW(nullptr,
                                            L"该快捷键已被其他程序占用，请换一个组合键。",
                                            L"Blink Ray", MB_OK | MB_ICONWARNING);
                            }
                        }
                    } else if (cmd == kTrayAutoStart) {
                        SetAutoStartEnabled(!IsAutoStartEnabled());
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
            if (app->hotkey_registered) {
                UnregisterHotKey(hwnd, kHotkeyId);
                app->hotkey_registered = false;
            }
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
        0, wc.lpszClassName, L"Blink Ray",
        0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, instance, app.get());
    if (!host) {
        OleUninitialize();
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    // Tray icon (uses BlinkSearch.ico resource ID 101)
    app->nid.cbSize = sizeof(app->nid);
    app->nid.hWnd = host;
    app->nid.uID = 1;
    app->nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    app->nid.uCallbackMessage = kMsgTray;
    app->nid.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    if (!app->nid.hIcon) app->nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    const std::wstring tip = L"Blink Ray (" + blink::core::FormatShortcutText(app->settings.quick_search_hotkey) + L")";
    wcsncpy_s(app->nid.szTip, tip.c_str(), _TRUNCATE);
    app->tray_added = Shell_NotifyIconW(NIM_ADD, &app->nid) != FALSE;

    // Register configured global hotkey (fallback to Alt+Shift+Space if occupied)
    if (!RegisterConfiguredHotkey(app.get())) {
        app->settings.quick_search_hotkey = {VK_SPACE, false, true, true};
        RegisterConfiguredHotkey(app.get());
    }

    blink::quicksearch::QuickSearchCallbacks cbs;
    cbs.get_file_index = [p = app.get()]() -> const blink::core::BlkIndex* {
        return p->file_index.IsOpen() ? &p->file_index : nullptr;
    };
    cbs.on_expand_to_blink = [](const std::wstring& query) {
        if (blink::quicksearch::IsBlinkSetAsDefaultFileManager()) {
            const std::wstring blink_exe = blink::quicksearch::FindInstalledBlinkExe();
            if (!blink_exe.empty()) {
                const std::wstring params = query.empty()
                    ? std::wstring(L"--new-window")
                    : (L"--new-window --search \"" + query + L"\"");
                ShellExecuteW(nullptr, L"open", blink_exe.c_str(), params.c_str(), nullptr, SW_SHOWNORMAL);
                return;
            }
        }
        blink::quicksearch::OpenSystemDefaultFileManager(query);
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

    // Silent launch: stay quietly in System Tray until global hotkey or tray click!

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
