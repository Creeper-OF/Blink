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
            } else if (!arg.empty() && arg[0] != L'-' && opts.initial_path.empty()) {
                opts.initial_path = arg;
            }
        }
        LocalFree(argv);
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
                if (!IsWindowVisible(existing) && opts.initial_path.empty()) {
                    COPYDATASTRUCT cds{};
                    cds.dwData = 0x424C4B31u; // "BLK1"
                    cds.cbData = sizeof(wchar_t);
                    wchar_t empty_w = L'\0';
                    cds.lpData = &empty_w;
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
