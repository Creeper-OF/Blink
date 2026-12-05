#include "BlinkWindow.h"
#include "DragDrop.h"
#include "EmbeddedModes.h"
#include "Updater.h"

#include <ole2.h>
#include <shellapi.h>
#include <string>
#include <thread>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int cmd_show) {
    // Fast built-in sub-modes so a single standalone Blink.exe provides 100% full functionality
    // without needing separate BlinkShellHost.exe or BlinkIndexService.exe binaries!
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring a = argv[i];
            if (a == L"--register-volatile") {
                LocalFree(argv);
                return blink::app::RegisterVolatileAssocSilently() ? 0 : 1;
            }
            if (a == L"--shell-host") {
                const int rc = blink::app::RunEmbeddedShellHost(argc, argv);
                LocalFree(argv);
                return rc;
            }
            if (a == L"--index-build") {
                const int rc = blink::app::RunEmbeddedIndexBuild(argc, argv);
                LocalFree(argv);
                return rc;
            }
        }
    }

    LARGE_INTEGER start_qpc{}, freq{};
    QueryPerformanceCounter(&start_qpc);
    QueryPerformanceFrequency(&freq);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);

    blink::app::StartupOptions opts;
    opts.start_qpc = start_qpc.QuadPart;
    opts.qpc_freq = freq.QuadPart > 0 ? freq.QuadPart : 1;
    bool explicit_new_window = false;

    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring arg = argv[i];
            if (arg == L"--measure-startup") {
                opts.measure_startup = true;
            } else if (arg == L"--minimized") {
                opts.start_minimized = true;
            } else if (arg == L"--new-window") {
                explicit_new_window = true;
            } else if (arg == L"--cleanup-old" && i + 1 < argc) {
                const DWORD old_pid = static_cast<DWORD>(_wtoi(argv[++i]));
                std::wstring old_path;
                if (i + 1 < argc && argv[i + 1][0] != L'-') {
                    old_path = argv[++i];
                }
                blink::app::CleanupOldExecutableAfterUpdate(old_pid, old_path);
            } else if (arg == L"--measure-out" && i + 1 < argc) {
                opts.measure_out_path = argv[++i];
            } else if (arg == L"--bench-dir" && i + 1 < argc) {
                opts.bench_dir = argv[++i];
            } else if (arg == L"--open" && i + 1 < argc) {
                opts.initial_path = argv[++i];
            } else if (arg == L"--search" && i + 1 < argc) {
                opts.initial_search = argv[++i];
            } else if (arg == L"--select" && i + 1 < argc) {
                opts.initial_select = argv[++i];
            } else if (arg.size() > 8 && _wcsnicmp(arg.c_str(), L"/select,", 8) == 0) {
                opts.initial_select = arg.substr(8);
            } else if (_wcsicmp(arg.c_str(), L"/select") == 0 && i + 1 < argc) {
                opts.initial_select = argv[++i];
            } else if (!arg.empty() && arg[0] != L'-' && arg[0] != L'/' && opts.initial_path.empty()) {
                opts.initial_path = arg;
            }
        }
        LocalFree(argv);
    }

    // If another app (e.g. QQ / WeChat / browser) invoked Blink with a file path, promote it to
    // initial_select so Blink navigates to its parent folder and highlights/scrolls to the exact file!
    if (opts.initial_select.empty() && !opts.initial_path.empty()) {
        const DWORD fattr = GetFileAttributesW(opts.initial_path.c_str());
        if (fattr != INVALID_FILE_ATTRIBUTES && !(fattr & FILE_ATTRIBUTE_DIRECTORY)) {
            opts.initial_select = opts.initial_path;
            opts.initial_path.clear();
        }
    }

    // Handle Windows virtual Shell namespace paths when Blink is the default file manager:
    // - This PC (::{20D04FE0-3AEA-1069-A2D8-08002B30309D}) -> open Blink Home & Drives
    // - Control Panel, Recycle Bin, Network, etc. (any other ::{...} / shell:...) -> hand off directly to explorer.exe
    if (!opts.initial_path.empty()) {
        std::wstring low_p = opts.initial_path;
        for (wchar_t& ch : low_p) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        const bool is_shell_ns = (low_p.find(L"::{") != std::wstring::npos) ||
                                 (low_p.rfind(L"shell:", 0) == 0);
        if (is_shell_ns) {
            // This PC CLSID (and only This PC itself, not a Control Panel sub-item inside it)
            const bool is_this_pc_only =
                (low_p == L"::{20d04fe0-3aea-1069-a2d8-08002b30309d}") ||
                (low_p == L"shell:::{20d04fe0-3aea-1069-a2d8-08002b30309d}");
            if (is_this_pc_only) {
                opts.initial_path.clear(); // Open Blink Home & Drives!
            } else {
                wchar_t win_dir[MAX_PATH]{};
                GetWindowsDirectoryW(win_dir, MAX_PATH);
                const std::wstring exp_exe = std::wstring(win_dir) + L"\\explorer.exe";
                std::wstring cmd = L"\"" + exp_exe + L"\" \"" + opts.initial_path + L"\"";
                STARTUPINFOW si{sizeof(si)};
                PROCESS_INFORMATION pi{};
                if (CreateProcessW(exp_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
                OleUninitialize();
                return 0;
            }
        }
    }

    // Primary-owner mutex: allows multiple Blink windows side-by-side for drag-and-drop,
    // while guaranteeing ONLY ONE System Tray icon and ONE ShareServer/ClipboardSync owner!
    HANDLE primary_mutex = nullptr;
    if (explicit_new_window) {
        opts.is_primary_instance = false;
    } else if (!opts.measure_startup && opts.bench_dir.empty()) {
        primary_mutex = CreateMutexW(nullptr, FALSE, L"Local\\BlinkV2PrimaryOwnerMutex");
        if (primary_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            opts.is_primary_instance = false;
            // If primary window is currently hidden in the System Tray and no explicit --new-window
            // was requested, wake up the hidden primary window instead of leaving it invisible.
            if (HWND existing = FindWindowW(L"BlinkV2MainWindowClass", nullptr)) {
                if (!opts.initial_search.empty()) {
                    COPYDATASTRUCT cds{};
                    cds.dwData = 0x424C4B32u; // "BLK2" -> ExpandFromQuickSearch
                    cds.cbData = static_cast<DWORD>((opts.initial_search.size() + 1) * sizeof(wchar_t));
                    cds.lpData = const_cast<wchar_t*>(opts.initial_search.c_str());
                    SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                        SMTO_ABORTIFHUNG, 2000, nullptr);
                    CloseHandle(primary_mutex);
                    OleUninitialize();
                    return 0;
                }
                if (!opts.initial_select.empty()) {
                    COPYDATASTRUCT cds{};
                    cds.dwData = 0x424C4B33u; // "BLK3" -> RevealTargetInBlink
                    cds.cbData = static_cast<DWORD>((opts.initial_select.size() + 1) * sizeof(wchar_t));
                    cds.lpData = const_cast<wchar_t*>(opts.initial_select.c_str());
                    SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                        SMTO_ABORTIFHUNG, 2000, nullptr);
                    CloseHandle(primary_mutex);
                    OleUninitialize();
                    return 0;
                }
                // Fast-forward external app invocations (QQ / WeChat / Explorer / etc.) directly to
                // the already-running primary Blink instance (<5ms, zero cold D3D11/index reload!)
                if (!opts.initial_path.empty() || !IsWindowVisible(existing)) {
                    COPYDATASTRUCT cds{};
                    cds.dwData = 0x424C4B31u; // "BLK1"
                    if (!opts.initial_path.empty()) {
                        cds.cbData = static_cast<DWORD>((opts.initial_path.size() + 1) * sizeof(wchar_t));
                        cds.lpData = const_cast<wchar_t*>(opts.initial_path.c_str());
                    } else {
                        static wchar_t empty_w = L'\0';
                        cds.cbData = sizeof(wchar_t);
                        cds.lpData = &empty_w;
                    }
                    SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                        SMTO_ABORTIFHUNG, 2000, nullptr);
                    CloseHandle(primary_mutex);
                    OleUninitialize();
                    return 0;
                }
            }
            CloseHandle(primary_mutex);
            primary_mutex = nullptr;
        }
    }

    int exit_code = 1;
    {
        blink::app::BlinkWindow window(std::move(opts));
        if (window.Create(instance, cmd_show)) {
            exit_code = window.RunMessageLoop();
            // Hard shutdown watchdog: after the main window & tray icon are gone, guarantee
            // no lingering background socket/WinHTTP/WinFsp thread can keep a zombie Blink.exe alive.
            std::thread([]() {
                Sleep(1500);
                ExitProcess(0);
            }).detach();
        }
    }
    blink::remote::ShutdownRemoteSessions();

    blink::ui::ReleaseSharedDCompDevices();
    if (primary_mutex) CloseHandle(primary_mutex);
    OleUninitialize();
    return exit_code;
}
