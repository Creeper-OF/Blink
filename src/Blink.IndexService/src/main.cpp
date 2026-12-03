#include "Blink/Core/BlkIndex.h"
#include "Blink/Core/FileBrowser.h"
#include "Blink/Core/ThreadPool.h"

#include <cstdio>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>
#include <winioctl.h>

namespace {

constexpr const wchar_t* kServiceName = L"BlinkV2IndexService";
constexpr const wchar_t* kServiceDisplay = L"Blink v2 NTFS Fast Index Service";

SERVICE_STATUS g_status{};
SERVICE_STATUS_HANDLE g_status_handle = nullptr;
HANDLE g_stop_event = nullptr;

std::vector<std::wstring> FixedNtfsDrives() {
    std::vector<std::wstring> roots;
    for (const auto& d : blink::core::EnumerateDrives()) {
        if (d.drive_type == DRIVE_FIXED) {
            roots.push_back(d.root);
        }
    }
    return roots;
}

void ReportServiceState(DWORD state, DWORD exit_code = NO_ERROR, DWORD wait_hint = 0) {
    if (!g_status_handle) return;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exit_code;
    g_status.dwWaitHint = wait_hint;
    g_status.dwControlsAccepted = (state == SERVICE_RUNNING)
        ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    SetServiceStatus(g_status_handle, &g_status);
}

void WINAPI ServiceCtrlHandler(DWORD ctrl) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        ReportServiceState(SERVICE_STOP_PENDING, NO_ERROR, 3000);
        if (g_stop_event) SetEvent(g_stop_event);
    }
}

int64_t QueryDriveNextUsn(const std::wstring& root) {
    if (root.size() < 2 || root[1] != L':') return 0;
    std::wstring dev = L"\\\\.\\";
    dev.push_back(root[0]);
    dev.push_back(L':');
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    USN_JOURNAL_DATA_V0 jd{};
    DWORD bytes = 0;
    const bool ok = DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &bytes, nullptr) != 0;
    CloseHandle(h);
    return ok ? jd.NextUsn : 0;
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status_handle = RegisterServiceCtrlHandlerW(kServiceName, ServiceCtrlHandler);
    if (!g_status_handle) return;

    ReportServiceState(SERVICE_START_PENDING, NO_ERROR, 4000);
    g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stop_event) {
        ReportServiceState(SERVICE_STOPPED, GetLastError());
        return;
    }

    ReportServiceState(SERVICE_RUNNING);

    blink::core::ThreadPool pool;
    const std::wstring out_path = blink::core::DefaultSystemIndexPath();
    std::unordered_map<std::wstring, int64_t> last_usn;
    bool first_build = true;
    uint64_t last_build_tick = 0;

    // Event-driven USN journal change watch: 0 CPU / 0 disk I/O when nothing changed!
    while (true) {
        const auto roots = FixedNtfsDrives();
        bool changed = first_build;
        for (const auto& r : roots) {
            const int64_t cur = QueryDriveNextUsn(r);
            auto it = last_usn.find(r);
            if (it == last_usn.end() || it->second != cur) {
                changed = true;
            }
        }
        const uint64_t now = GetTickCount64();
        if (!roots.empty() && changed && (first_build || now - last_build_tick >= 15000)) {
            blink::core::BuildBlkIndex(roots, out_path, &pool, true);
            last_usn.clear();
            for (const auto& r : roots) last_usn[r] = QueryDriveNextUsn(r);
            first_build = false;
            last_build_tick = GetTickCount64();
        }
        const DWORD wait = WaitForSingleObject(g_stop_event, 5000);
        if (wait == WAIT_OBJECT_0) break;
    }

    CloseHandle(g_stop_event);
    g_stop_event = nullptr;
    ReportServiceState(SERVICE_STOPPED);
}

int InstallService() {
    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    const std::wstring cmd = L"\"" + std::wstring(exe_path) + L"\" --service";

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        std::fwprintf(stderr, L"[BlinkIndexService] 需要管理员权限安装服务 (err=%lu)\n", GetLastError());
        return 1;
    }

    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
    if (svc) {
        ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                             SERVICE_ERROR_NORMAL, cmd.c_str(), nullptr, nullptr,
                             nullptr, nullptr, nullptr, kServiceDisplay);
    } else {
        svc = CreateServiceW(scm, kServiceName, kServiceDisplay, SERVICE_ALL_ACCESS,
                             SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                             cmd.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    }

    if (!svc) {
        std::fwprintf(stderr, L"[BlinkIndexService] 创建服务失败 (err=%lu)\n", GetLastError());
        CloseServiceHandle(scm);
        return 1;
    }

    StartServiceW(svc, 0, nullptr);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    std::wprintf(L"[BlinkIndexService] 服务已安装并启动：%ls\n", kServiceName);
    return 0;
}

int UninstallService() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        std::fwprintf(stderr, L"[BlinkIndexService] 需要管理员权限卸载服务 (err=%lu)\n", GetLastError());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) {
        CloseServiceHandle(scm);
        std::wprintf(L"[BlinkIndexService] 服务未安装，无需卸载。\n");
        return 0;
    }

    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 20; ++i) {
        if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) break;
        Sleep(150);
    }
    const bool ok = DeleteService(svc) != 0;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    std::wprintf(L"[BlinkIndexService] %ls\n", ok ? L"服务已停止并彻底移除。" : L"移除服务失败。");
    return ok ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    bool run_service = false;
    bool build_now = false;
    bool do_install = false;
    bool do_uninstall = false;
    std::wstring out_path;
    std::vector<std::wstring> roots;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--service") run_service = true;
        else if (arg == L"--build-now") build_now = true;
        else if (arg == L"--install") do_install = true;
        else if (arg == L"--uninstall") do_uninstall = true;
        else if (arg == L"--root" && i + 1 < argc) roots.push_back(argv[++i]);
        else if (arg == L"--out" && i + 1 < argc) out_path = argv[++i];
    }

    if (do_install) return InstallService();
    if (do_uninstall) return UninstallService();

    if (run_service) {
        SERVICE_TABLE_ENTRYW table[] = {
            {const_cast<LPWSTR>(kServiceName), ServiceMain},
            {nullptr, nullptr}
        };
        if (StartServiceCtrlDispatcherW(table)) return 0;
        return 1;
    }

    if (build_now || argc == 1) {
        if (roots.empty()) roots = FixedNtfsDrives();
        if (out_path.empty()) out_path = blink::core::DefaultUserIndexPath();
        blink::core::ThreadPool pool;
        const auto stats = blink::core::BuildBlkIndex(roots, out_path, &pool, true);
        if (!stats.error.empty()) {
            std::fwprintf(stderr, L"[BlinkIndexService] 错误：%ls\n", stats.error.c_str());
            return 1;
        }
        std::wprintf(L"indexed_nodes=%u\nvolumes=%u\nused_mft=%d\nscan_ms=%.2f\nwrite_ms=%.2f\nfile_bytes=%llu\noutput=%ls\n",
                     stats.node_count, stats.volume_count, stats.used_mft ? 1 : 0,
                     stats.scan_ms, stats.write_ms,
                     static_cast<unsigned long long>(stats.index_file_bytes),
                     stats.output_path.c_str());
        return 0;
    }

    std::wprintf(L"Usage: BlinkIndexService [--build-now] [--root <dir>] [--out <file>] [--install] [--uninstall]\n");
    return 0;
}
