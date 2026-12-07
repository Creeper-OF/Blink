#include "Blink/Core/Logger.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace blink::core {

namespace {

std::atomic<bool> g_log_enabled{false};
std::mutex g_log_mu;
HANDLE g_log_file = INVALID_HANDLE_VALUE;
std::wstring g_log_path;
uint64_t g_log_bytes = 0;
constexpr uint64_t kMaxLogBytes = 10ULL * 1024ULL * 1024ULL; // 10 MB cap per file

std::mutex g_scope_mu;
std::wstring g_last_ui_scope = L"idle";
std::atomic<uint64_t> g_last_ui_enter_tick{0};
std::atomic<bool> g_in_ui_scope{false};
std::wstring g_last_remote_op = L"none";

std::atomic<bool> g_wd_running{false};
std::atomic<HWND> g_wd_hwnd{nullptr};
std::thread g_wd_thread;

std::string WideToUtf8Local(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

void PruneOldLogsLocked(const std::wstring& dir) {
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\blink_*.log").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                files.push_back(fd.cFileName);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (files.size() <= 5) return;
    std::sort(files.begin(), files.end());
    for (size_t i = 0; i + 5 < files.size(); ++i) {
        DeleteFileW((dir + L"\\" + files[i]).c_str());
    }
}

void OpenNewLogFileLocked() {
    if (g_log_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_log_file);
        g_log_file = INVALID_HANDLE_VALUE;
    }
    const std::wstring dir = GetLogDirectory();
    if (dir.empty()) return;
    CreateDirectoryW(dir.c_str(), nullptr);
    PruneOldLogsLocked(dir);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t fname[64]{};
    swprintf_s(fname, L"blink_%04u%02u%02u_%02u%02u%02u.log",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    g_log_path = dir + L"\\" + fname;
    g_log_file = CreateFileW(g_log_path.c_str(), FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_log_bytes = 0;
    if (g_log_file != INVALID_HANDLE_VALUE) {
        static const char kBom[] = "\xEF\xBB\xBF";
        DWORD w = 0;
        WriteFile(g_log_file, kBom, 3, &w, nullptr);
        g_log_bytes += w;
    }
}

void WriteRawLineLocked(const wchar_t* category, const std::wstring& msg) {
    if (g_log_file == INVALID_HANDLE_VALUE || g_log_bytes >= kMaxLogBytes) {
        OpenNewLogFileLocked();
    }
    if (g_log_file == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t prefix[96]{};
    swprintf_s(prefix, L"[%02u:%02u:%02u.%03u][tid=%lu][%ls] ",
               st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
               GetCurrentThreadId(), category ? category : L"GEN");
    const std::string utf8 = WideToUtf8Local(std::wstring(prefix) + msg + L"\r\n");
    DWORD written = 0;
    WriteFile(g_log_file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    g_log_bytes += written;
}

} // namespace

std::wstring GetLogDirectory() {
    wchar_t local_app[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH) == 0) return {};
    const std::wstring base = std::wstring(local_app) + L"\\BlinkV2";
    CreateDirectoryW(base.c_str(), nullptr);
    return base + L"\\logs";
}

std::wstring GetCurrentLogFilePath() {
    std::lock_guard<std::mutex> lk(g_log_mu);
    return g_log_path;
}

void SetFullLogEnabled(bool enabled) {
    const bool prev = g_log_enabled.exchange(enabled, std::memory_order_acq_rel);
    if (enabled && !prev) {
        std::lock_guard<std::mutex> lk(g_log_mu);
        OpenNewLogFileLocked();
        WriteRawLineLocked(L"SYS", L"=== Blink Full Diagnostic Log Started (PID=" +
                                   std::to_wstring(GetCurrentProcessId()) + L") ===");
    } else if (!enabled && prev) {
        std::lock_guard<std::mutex> lk(g_log_mu);
        WriteRawLineLocked(L"SYS", L"=== Blink Full Diagnostic Log Stopped ===");
        if (g_log_file != INVALID_HANDLE_VALUE) {
            CloseHandle(g_log_file);
            g_log_file = INVALID_HANDLE_VALUE;
        }
    }
}

bool IsFullLogEnabled() noexcept {
    return g_log_enabled.load(std::memory_order_acquire);
}

void LogLine(const wchar_t* category, const std::wstring& msg) {
    if (!g_log_enabled.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_log_mu);
    WriteRawLineLocked(category, msg);
}

void EnterUiScope(const wchar_t* scope_name) noexcept {
    g_last_ui_enter_tick.store(GetTickCount64(), std::memory_order_release);
    g_in_ui_scope.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_scope_mu);
    g_last_ui_scope = scope_name ? scope_name : L"unknown";
}

void LeaveUiScope(const wchar_t*, uint64_t enter_tick) noexcept {
    g_in_ui_scope.store(false, std::memory_order_release);
    const uint64_t dt = GetTickCount64() - enter_tick;
    if (dt >= 60 && IsFullLogEnabled()) {
        std::wstring sc;
        {
            std::lock_guard<std::mutex> lk(g_scope_mu);
            sc = g_last_ui_scope;
        }
        LogLine(L"UI_SLOW", sc + L" took " + std::to_wstring(dt) + L"ms");
    }
}

void SetLastRemoteOp(const std::wstring& op) {
    if (!g_log_enabled.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_scope_mu);
    g_last_remote_op = op;
}

void StartUiWatchdog(HWND main_hwnd) {
    g_wd_hwnd.store(main_hwnd, std::memory_order_release);
    if (g_wd_running.exchange(true, std::memory_order_acq_rel)) return;
    g_wd_thread = std::thread([]() {
        int consecutive_hangs = 0;
        while (g_wd_running.load(std::memory_order_acquire)) {
            Sleep(500);
            if (!g_wd_running.load(std::memory_order_acquire)) break;
            if (!IsFullLogEnabled()) {
                consecutive_hangs = 0;
                continue;
            }
            HWND hw = g_wd_hwnd.load(std::memory_order_acquire);
            if (!hw || !IsWindow(hw)) continue;
            DWORD_PTR res = 0;
            const LRESULT ok = SendMessageTimeoutW(hw, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 500, &res);
            if (ok == 0) {
                ++consecutive_hangs;
                std::wstring scope, rem_op;
                {
                    std::lock_guard<std::mutex> lk(g_scope_mu);
                    scope = g_last_ui_scope;
                    rem_op = g_last_remote_op;
                }
                const uint64_t entered = g_last_ui_enter_tick.load(std::memory_order_acquire);
                const uint64_t stuck_ms = (entered > 0) ? (GetTickCount64() - entered) : 0;
                LogLine(L"WATCHDOG",
                        L"!!! UI THREAD UNRESPONSIVE (#" + std::to_wstring(consecutive_hangs) +
                        L", ~" + std::to_wstring(consecutive_hangs * 500) + L"ms) !!! " +
                        L"in_scope=" + (g_in_ui_scope.load() ? L"1" : L"0") +
                        L" last_ui_scope=[" + scope + L"] elapsed=" + std::to_wstring(stuck_ms) +
                        L"ms | last_remote_op=[" + rem_op + L"]");
            } else if (consecutive_hangs > 0) {
                LogLine(L"WATCHDOG", L"UI thread recovered after " + std::to_wstring(consecutive_hangs * 500) + L"ms");
                consecutive_hangs = 0;
            }
        }
    });
    g_wd_thread.detach();
}

void StopUiWatchdog() {
    g_wd_running.store(false, std::memory_order_release);
}

} // namespace blink::core
