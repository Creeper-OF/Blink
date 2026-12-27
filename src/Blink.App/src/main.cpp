#include "BlinkWindow.h"
#include "Blink/Agent/AgentBridge.h"
#include "Blink/Core/Logger.h"
#include "DragDrop.h"
#include "EmbeddedModes.h"
#include "Updater.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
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
            if (a == L"--mcp") {
                std::wstring idx_path;
                for (int j = i + 1; j + 1 < argc; ++j) {
                    if (std::wstring(argv[j]) == L"--index") {
                        idx_path = argv[j + 1];
                        break;
                    }
                }
                LocalFree(argv);
                return blink::agent::RunMcpStdioServer(idx_path);
            }
            if (a == L"--agent" || a == L"--agent-cli") {
                std::vector<std::wstring> agent_args;
                for (int j = i + 1; j < argc; ++j) {
                    agent_args.emplace_back(argv[j]);
                }
                LocalFree(argv);
                return blink::agent::RunAgentCli(agent_args);
            }
        }
    }

    LARGE_INTEGER start_qpc{}, freq{};
    QueryPerformanceCounter(&start_qpc);
    QueryPerformanceFrequency(&freq);

    blink::app::StartupOptions opts;
    opts.start_qpc = start_qpc.QuadPart;
    opts.qpc_freq = freq.QuadPart > 0 ? freq.QuadPart : 1;
    bool explicit_new_window = false;

    if (argv) {
        std::vector<std::wstring> cli_args;
        cli_args.reserve(argc > 1 ? static_cast<size_t>(argc - 1) : 0);
        for (int i = 1; i < argc; ++i) cli_args.emplace_back(argv[i]);
        LocalFree(argv);
        argv = nullptr;

        for (size_t idx = 0; idx < cli_args.size(); ++idx) {
            const std::wstring& arg = cli_args[idx];
            std::wstring parsed_select;
            if (blink::core::TryParseSelectCliArg(cli_args, idx, parsed_select)) {
                opts.initial_select = std::move(parsed_select);
            } else if (blink::core::IsIgnoredExplorerSwitchArg(arg)) {
                continue;
            } else if (arg == L"--debug-mount-log" || arg == L"--full-log") {
                blink::core::SetFullLogEnabled(true);
                blink::remote::SetMountDebugLogEnabled(true);
            } else if (arg == L"--measure-startup") {
                opts.measure_startup = true;
            } else if (arg == L"--minimized") {
                opts.start_minimized = true;
            } else if (arg == L"--new-window") {
                explicit_new_window = true;
            } else if (arg == L"--cleanup-old" && idx + 1 < cli_args.size()) {
                const DWORD old_pid = static_cast<DWORD>(_wtoi(cli_args[++idx].c_str()));
                std::wstring old_path;
                if (idx + 1 < cli_args.size() && !cli_args[idx + 1].empty() && cli_args[idx + 1][0] != L'-') {
                    old_path = cli_args[++idx];
                }
                blink::app::CleanupOldExecutableAfterUpdate(old_pid, old_path);
            } else if (arg == L"--measure-out" && idx + 1 < cli_args.size()) {
                opts.measure_out_path = cli_args[++idx];
            } else if (arg == L"--bench-dir" && idx + 1 < cli_args.size()) {
                opts.bench_dir = cli_args[++idx];
            } else if (arg == L"--open" && idx + 1 < cli_args.size()) {
                opts.initial_path = cli_args[++idx];
            } else if (arg == L"--search" && idx + 1 < cli_args.size()) {
                opts.initial_search = cli_args[++idx];
            } else if (!arg.empty() && arg[0] != L'-' && arg[0] != L'/' && opts.initial_path.empty()) {
                opts.initial_path = arg;
            }
        }
    }

    // Handle Windows virtual Shell namespace paths BEFORE loading OLE/D3D11:
    if (!opts.initial_path.empty()) {
        std::wstring low_p = opts.initial_path;
        for (wchar_t& ch : low_p) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        const bool is_shell_ns = (low_p.find(L"::{") != std::wstring::npos) ||
                                 (low_p.rfind(L"shell:", 0) == 0);
        if (is_shell_ns) {
            const bool is_this_pc_only =
                (low_p == L"::{20d04fe0-3aea-1069-a2d8-08002b30309d}") ||
                (low_p == L"shell:::{20d04fe0-3aea-1069-a2d8-08002b30309d}");
            if (is_this_pc_only) {
                opts.initial_path.clear();
            } else if (blink::core::IsRecycleBinPath(opts.initial_path)) {
                opts.initial_path = blink::core::kRecycleBinVirtualPath;
            } else {
                // Resolve filesystem-backed Shell GUID / KnownFolder paths (e.g. Downloads, Desktop, UserFiles)
                // directly to their real filesystem directory so SHOpenFolderAndSelectItems stays in Blink!
                std::wstring resolved_fs;
                const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                PIDLIST_ABSOLUTE ns_pidl = nullptr;
                if (SUCCEEDED(SHParseDisplayName(opts.initial_path.c_str(), nullptr, &ns_pidl, 0, nullptr)) && ns_pidl) {
                    PWSTR fs_raw = nullptr;
                    if (SUCCEEDED(SHGetNameFromIDList(ns_pidl, SIGDN_FILESYSPATH, &fs_raw)) && fs_raw) {
                        if (fs_raw[0] != L'\0') resolved_fs = fs_raw;
                        CoTaskMemFree(fs_raw);
                    }
                    CoTaskMemFree(ns_pidl);
                }
                if (SUCCEEDED(hr_co)) CoUninitialize();

                if (!resolved_fs.empty()) {
                    opts.initial_path = std::move(resolved_fs);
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
                    return 0;
                }
            }
        }
    }

    // ULTRA-FAST RELAY PATH (<3ms): BEFORE OleInitialize or any delay-loaded D3D11/D2D1/WIC DLL!
    // Grants foreground activation right via AllowSetForegroundWindow so the new window pops on top!
    if (!explicit_new_window && !opts.measure_startup && opts.bench_dir.empty()) {
        if (HWND existing = FindWindowW(L"BlinkV2MainWindowClass", nullptr)) {
            DWORD existing_pid = 0;
            GetWindowThreadProcessId(existing, &existing_pid);
            if (existing_pid != 0) AllowSetForegroundWindow(existing_pid);
            DWORD_PTR res = 0;
            if (!opts.initial_search.empty()) {
                COPYDATASTRUCT cds{};
                cds.dwData = 0x424C4B32u;
                cds.cbData = static_cast<DWORD>((opts.initial_search.size() + 1) * sizeof(wchar_t));
                cds.lpData = const_cast<wchar_t*>(opts.initial_search.c_str());
                if (SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                        SMTO_ABORTIFHUNG, 1500, &res) && res == TRUE) {
                    return 0;
                }
            } else if (!opts.initial_select.empty()) {
                COPYDATASTRUCT cds{};
                cds.dwData = 0x424C4B33u;
                cds.cbData = static_cast<DWORD>((opts.initial_select.size() + 1) * sizeof(wchar_t));
                cds.lpData = const_cast<wchar_t*>(opts.initial_select.c_str());
                if (SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                        SMTO_ABORTIFHUNG, 1500, &res) && res == TRUE) {
                    return 0;
                }
            } else {
                COPYDATASTRUCT cds{};
                cds.dwData = 0x424C4B31u;
                static wchar_t empty_w = L'\0';
                if (!opts.initial_path.empty()) {
                    cds.cbData = static_cast<DWORD>((opts.initial_path.size() + 1) * sizeof(wchar_t));
                    cds.lpData = const_cast<wchar_t*>(opts.initial_path.c_str());
                } else {
                    cds.cbData = sizeof(wchar_t);
                    cds.lpData = &empty_w;
                }
                if (SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                        SMTO_ABORTIFHUNG, 1500, &res) && res == TRUE) {
                    return 0;
                }
            }
        }
    }

    wchar_t dbg_env[8]{};
    if ((GetEnvironmentVariableW(L"BLINK_DEBUG_MOUNT_LOG", dbg_env, 8) > 0 && dbg_env[0] == L'1') ||
        (GetEnvironmentVariableW(L"BLINK_FULL_LOG", dbg_env, 8) > 0 && dbg_env[0] == L'1')) {
        blink::core::SetFullLogEnabled(true);
        blink::remote::SetMountDebugLogEnabled(true);
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    OleInitialize(nullptr);

    // Cold-start file-path promotion to initial_select
    if (opts.initial_select.empty() && !opts.initial_path.empty()) {
        const DWORD fattr = GetFileAttributesW(opts.initial_path.c_str());
        if (fattr != INVALID_FILE_ATTRIBUTES && !(fattr & FILE_ATTRIBUTE_DIRECTORY)) {
            opts.initial_select = opts.initial_path;
            opts.initial_path.clear();
        }
    }

    HANDLE primary_mutex = nullptr;
    if (explicit_new_window) {
        opts.is_primary_instance = false;
    } else if (!opts.measure_startup && opts.bench_dir.empty()) {
        primary_mutex = CreateMutexW(nullptr, FALSE, L"Local\\BlinkV2PrimaryOwnerMutex");
        if (primary_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            opts.is_primary_instance = false;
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
