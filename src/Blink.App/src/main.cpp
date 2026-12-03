#include "BlinkWindow.h"
#include "DragDrop.h"
#include "EmbeddedModes.h"

#include <ole2.h>
#include <shellapi.h>
#include <string>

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

    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring arg = argv[i];
            if (arg == L"--measure-startup") {
                opts.measure_startup = true;
            } else if (arg == L"--minimized") {
                opts.start_minimized = true;
            } else if (arg == L"--measure-out" && i + 1 < argc) {
                opts.measure_out_path = argv[++i];
            } else if (arg == L"--bench-dir" && i + 1 < argc) {
                opts.bench_dir = argv[++i];
            } else if (arg == L"--open" && i + 1 < argc) {
                opts.initial_path = argv[++i];
            } else if (!arg.empty() && arg[0] != L'-' && opts.initial_path.empty()) {
                opts.initial_path = arg;
            }
        }
        LocalFree(argv);
    }

    int exit_code = 1;
    {
        blink::app::BlinkWindow window(std::move(opts));
        if (window.Create(instance, cmd_show)) {
            exit_code = window.RunMessageLoop();
        }
    }
    blink::remote::ShutdownRemoteSessions();

    OleUninitialize();
    return exit_code;
}
